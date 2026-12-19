#include "naim/control/auth/login_links.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <string_view>

#include "naim/control/auth/auth_payload_service.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/infra/nullable_json.h"
#include "naim/control/infra/public_link.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr std::string_view kTokenPrefix = "naim_ll_";
constexpr std::size_t kTokenHexSize = 64;
constexpr std::size_t kMaxLabelSize = 80;
constexpr std::size_t kMaxUserAgentSize = 256;

}  // namespace

LoginLinks::LoginLinks(naim::ControllerStore& store, LoginLinkRedeemLimiter& limiter)
    : store_(store), limiter_(limiter) {}

json LoginLinks::SessionPayload(const naim::UserRecord& user,
                                const naim::AuthSessionRecord& session) {
  if (session.login_link_id <= 0) {
    return nullptr;
  }
  return json{{"link_id", session.login_link_id},
              {"owner", user.username},
              {"expires_at", ControllerTimeSupport::FormatApiUtcTimestamp(session.expires_at)}};
}

json LoginLinks::List(int user_id) const {
  const auto sessions = store_.LoadActiveAuthSessionsForUser(user_id);
  auto items = json::array();
  for (const auto& link : store_.LoadLoginLinksForUser(user_id)) {
    const auto active = std::ranges::count(sessions, link.id, &AuthSessionRecord::login_link_id);
    items.push_back(LinkPayload(link, static_cast<int>(active)));
  }
  return items;
}

ServiceResult LoginLinks::Create(const json& body, const AuditActor& actor) {
  if (!body.is_object()) {
    throw std::invalid_argument("the request body must be a JSON object");
  }
  const int hours = IntegerField(body, "hours", kDefaultHours, kMinHours, kMaxHours);
  const int max_uses = IntegerField(body, "max_uses", 1, 1, kMaxUses);
  // 256 random bits as 64 hex characters, after a prefix that names the kind.
  const auto token =
      std::string(kTokenPrefix) + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
  naim::LoginLinkRecord record;
  record.user_id = actor.user_id;
  record.token_hash = naim::ComputeSha256Hex(token);
  record.label = LabelField(body);
  record.expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(hours * 60 * 60);
  record.max_uses = max_uses;
  const auto link = store_.InsertLoginLink(record);
  Audit("login_link.create", "success", actor, link.id, {{"hours", hours}, {"max_uses", max_uses}});
  return ServiceResult{ServiceOutcome::Created,
                       json{{"link", LinkPayload(link, 0)},
                            {"token", token},
                            {"login_url", PublicLink("NAIM_LOGIN_LINK_PATH", token)},
                            {"token_visible_once", true}}};
}

ServiceResult LoginLinks::Revoke(int link_id, const AuditActor& actor) {
  const auto sessions =
      store_.RevokeLoginLink(actor.user_id, link_id, ControllerTimeSupport::UtcNowSqlTimestamp());
  if (!sessions.has_value()) {
    return ServiceResult::Refused(ServiceOutcome::NotFound, "not_found", "login link not found");
  }
  Audit("login_link.revoke", "success", actor, link_id, {{"sessions_revoked", *sessions}});
  return ServiceResult{ServiceOutcome::Ok,
                       json{{"revoked", true}, {"sessions_revoked", *sessions}}};
}

bool LoginLinks::Accepts(const std::string& address) const { return !limiter_.Blocked(address); }

std::expected<LoginLinks::Login, ServiceResult> LoginLinks::Open(const std::string& token,
                                                                 const Visitor& visitor) {
  if (!IsToken(token)) {
    return Fail("malformed_token", 0, visitor);
  }
  const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
  const auto link = store_.UseLoginLink(naim::ComputeSha256Hex(token), now, visitor.address);
  if (!link.has_value()) {
    return Fail("unknown_expired_revoked_or_used_up", 0, visitor);
  }
  const auto owner = store_.LoadUserById(link->user_id);
  if (!owner.has_value() || owner->disabled) {
    return Fail("user_disabled", link->id, visitor);
  }
  // The session ends together with the link.
  const auto session_token = naim::RandomTokenBase64(32);
  naim::AuthSessionRecord session;
  session.token_hash = naim::ComputeSha256Hex(session_token);
  session.user_id = owner->id;
  session.session_kind = "web";
  session.expires_at = link->expires_at;
  session.last_used_at = now;
  session.login_link_id = link->id;
  store_.InsertAuthSession(session);
  Audit("login_link.use", "success", {owner->id, visitor.address}, link->id,
        {{"user_agent", visitor.user_agent.substr(0, kMaxUserAgentSize)},
         {"use_count", link->use_count},
         {"max_uses", link->max_uses}});
  return Login{session_token, json{{"user", AuthPayloadService().BuildUserPayload(*owner)},
                                   {"login_link", SessionPayload(*owner, session)}}};
}

bool LoginLinks::IsToken(const std::string& text) {
  return text.size() == kTokenPrefix.size() + kTokenHexSize && text.starts_with(kTokenPrefix) &&
         std::ranges::all_of(text.substr(kTokenPrefix.size()), [](unsigned char item) {
           return std::isdigit(item) != 0 || (item >= 'a' && item <= 'f');
         });
}

int LoginLinks::IntegerField(const json& body, const char* key, int fallback, int min_value,
                             int max_value) {
  if (!body.contains(key) || body.at(key).is_null()) {
    return fallback;
  }
  if (!body.at(key).is_number_integer()) {
    throw std::invalid_argument(std::string(key) + " must be an integer");
  }
  const auto value = body.at(key).get<long long>();
  if (value < min_value || value > max_value) {
    throw std::invalid_argument(std::string(key) + " must be from " + std::to_string(min_value) +
                                " to " + std::to_string(max_value));
  }
  return static_cast<int>(value);
}

std::string LoginLinks::LabelField(const json& body) {
  if (!body.contains("label") || body.at("label").is_null()) {
    return "";
  }
  if (!body.at("label").is_string()) {
    throw std::invalid_argument("label must be a string");
  }
  const auto label = composition_support::Trim(body.at("label").get<std::string>());
  if (label.size() > kMaxLabelSize ||
      std::ranges::any_of(label, [](unsigned char item) { return std::iscntrl(item) != 0; })) {
    throw std::invalid_argument("label must have at most 80 characters and no control characters");
  }
  return label;
}

json LoginLinks::LinkPayload(const naim::LoginLinkRecord& link, int active_sessions) {
  return json{{"id", link.id},
              {"label", link.label},
              {"created_at", ControllerTimeSupport::FormatApiUtcTimestamp(link.created_at)},
              {"expires_at", ControllerTimeSupport::FormatApiUtcTimestamp(link.expires_at)},
              {"max_uses", link.max_uses},
              {"use_count", link.use_count},
              {"uses_left", std::max(0, link.max_uses - link.use_count)},
              {"last_used_at", NullableJson::ApiTime(link.last_used_at)},
              {"last_used_ip", NullableJson::Text(link.last_used_ip)},
              {"active_session_count", active_sessions},
              {"status", link.use_count >= link.max_uses ? "used_up" : "active"}};
}

std::unexpected<ServiceResult> LoginLinks::Fail(const std::string& reason, int link_id,
                                                const Visitor& visitor) {
  limiter_.RecordFailure(visitor.address);
  Audit("login_link.use", "failure", {0, visitor.address}, link_id,
        {{"reason", reason}, {"user_agent", visitor.user_agent.substr(0, kMaxUserAgentSize)}});
  return std::unexpected(
      ServiceResult::Refused(ServiceOutcome::Forbidden, "login_link_invalid",
                             "The login link is expired, revoked, used up or not valid."));
}

void LoginLinks::Audit(const std::string& event, const std::string& outcome,
                       const AuditActor& actor, int link_id, const json& detail) {
  store_.InsertAuthAuditEvent({0, event, outcome, actor.user_id,
                               link_id > 0 ? "login-link:" + std::to_string(link_id) : "",
                               actor.origin, detail.dump(), ""});
}

}  // namespace naim::controller
