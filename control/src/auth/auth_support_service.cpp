#include "naim/control/auth/auth_support_service.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/auth/webauthn_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/plane_runtime_token.h"

using nlohmann::json;

namespace {

constexpr int kBrowserSessionLifetimeSeconds = 12 * 60 * 60;
constexpr int kSshSessionLifetimeSeconds = 60 * 60;
constexpr std::size_t kMaxPendingAuthFlows = 1024;

template <typename PendingMap, typename PendingValue>
void InsertBoundedPendingFlow(
    PendingMap* values,
    const std::string& key,
    const PendingValue& value) {
  if (values->find(key) == values->end() && values->size() >= kMaxPendingAuthFlows) {
    const auto earliest = std::min_element(
        values->begin(),
        values->end(),
        [](const auto& left, const auto& right) {
          if (left.second.expires_at != right.second.expires_at) {
            return left.second.expires_at < right.second.expires_at;
          }
          return left.first < right.first;
        });
    if (earliest != values->end()) {
      values->erase(earliest);
    }
  }
  values->insert_or_assign(key, value);
}

std::string TrimCopy(const std::string &value) {
  const auto begin = value.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return "";
  }
  const auto end = value.find_last_not_of(" \t\r\n");
  return value.substr(begin, end - begin + 1);
}

std::string LowercaseCopy(std::string value) {
  std::transform(
      value.begin(), value.end(), value.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return value;
}

std::optional<std::string> GetEnvString(const char *key) {
  if (const char *value = std::getenv(key);
      value != nullptr && value[0] != '\0') {
    return std::string(value);
  }
  return std::nullopt;
}

std::string UtcNowSqlTimestamp() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t raw_time = std::chrono::system_clock::to_time_t(now);
  std::tm utc_time{};
#if defined(_WIN32)
  gmtime_s(&utc_time, &raw_time);
#else
  gmtime_r(&raw_time, &utc_time);
#endif
  std::ostringstream out;
  out << std::put_time(&utc_time, "%Y-%m-%d %H:%M:%S");
  return out.str();
}

std::string SqlTimestampAfterSeconds(int seconds) {
  const auto then =
      std::chrono::system_clock::now() + std::chrono::seconds(seconds);
  const std::time_t raw_time = std::chrono::system_clock::to_time_t(then);
  std::tm utc_time{};
#if defined(_WIN32)
  gmtime_s(&utc_time, &raw_time);
#else
  gmtime_r(&raw_time, &utc_time);
#endif
  std::ostringstream out;
  out << std::put_time(&utc_time, "%Y-%m-%d %H:%M:%S");
  return out.str();
}

std::optional<std::string> FindHeaderString(const HttpRequest &request,
                                            const std::string &key) {
  const auto it = request.headers.find(LowercaseCopy(key));
  if (it == request.headers.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<std::string> FindCookieValue(const HttpRequest &request,
                                           const std::string &name) {
  const auto cookie_header = FindHeaderString(request, "cookie");
  if (!cookie_header.has_value()) {
    return std::nullopt;
  }
  std::istringstream stream(*cookie_header);
  std::string item;
  while (std::getline(stream, item, ';')) {
    const auto eq = item.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    const std::string cookie_name = TrimCopy(item.substr(0, eq));
    if (cookie_name != name) {
      continue;
    }
    return TrimCopy(item.substr(eq + 1));
  }
  return std::nullopt;
}

std::optional<std::string> FindBearerToken(const HttpRequest &request) {
  const auto authorization = FindHeaderString(request, "authorization");
  if (!authorization.has_value()) {
    return std::nullopt;
  }
  const std::string lowered = LowercaseCopy(*authorization);
  if (lowered.rfind("bearer ", 0) != 0) {
    return std::nullopt;
  }
  return TrimCopy(authorization->substr(7));
}

// The interaction runtime of a plane forwards a direct client request to the
// controller with the plane runtime token, so the request gets the plane skill
// index and plane tools. The office service of the plane calls the model with
// the same token. The token is accepted only on the interaction chat routes of
// its plane and only for an interaction or office instance of that plane.
std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
PlaneRuntimeInteractionPrincipal(naim::ControllerStore &store,
                                 const HttpRequest &request,
                                 const std::string &plane_name) {
  const std::string route = "/api/v1/planes/" + plane_name + "/interaction/chat/completions";
  // The office also runs the reflection tools of the plane.
  const bool reflection = request.path == "/api/v1/planes/" + plane_name + "/reflection";
  if (request.method != "POST" ||
      (request.path != route && request.path != route + "/stream" &&
       request.path != route + "/prepare" && !reflection)) {
    return std::nullopt;
  }
  const auto bearer = FindBearerToken(request);
  const auto role = FindHeaderString(request, "x-naim-plane-runtime-role");
  const auto header_plane = FindHeaderString(request, "x-naim-plane-runtime-plane");
  const auto instance_name = FindHeaderString(request, "x-naim-plane-runtime-instance");
  const auto node_name = FindHeaderString(request, "x-naim-plane-runtime-node");
  // The office service of the plane calls the same route with its own role.
  const bool office = role.has_value() && *role == "office";
  if (!bearer.has_value() || !role.has_value() || (*role != "interaction" && !office) ||
      (reflection && !office) ||
      !header_plane.has_value() || *header_plane != plane_name ||
      !instance_name.has_value() || !node_name.has_value()) {
    return std::nullopt;
  }
  const auto expected = store.LoadPlaneRuntimeToken(plane_name);
  if (!expected.has_value() || !naim::PlaneRuntimeTokenMatches(*bearer, *expected)) {
    return std::nullopt;
  }
  const auto state = store.LoadDesiredState(plane_name);
  if (!state.has_value() ||
      std::none_of(state->instances.begin(), state->instances.end(),
                   [&](const naim::InstanceSpec &instance) {
                     return instance.role == (office ? naim::InstanceRole::Office
                                                     : naim::InstanceRole::Interaction) &&
                            instance.plane_name == plane_name &&
                            instance.name == *instance_name &&
                            instance.node_name == *node_name;
                   })) {
    return std::nullopt;
  }
  naim::UserRecord user;
  user.id = 0;
  const std::string principal = (office ? "plane-office:" : "plane-runtime:") + plane_name;
  user.username = principal;
  user.role = "service";
  naim::AuthSessionRecord session;
  session.token_hash = naim::ComputeSha256Hex(*bearer);
  session.user_id = 0;
  session.session_kind = "service";
  session.plane_name = plane_name;
  session.principal_id = principal;
  return std::make_pair(std::move(user), std::move(session));
}

std::optional<std::string>
FindControllerSessionToken(const HttpRequest &request) {
  if (const auto header_token =
          FindHeaderString(request, "x-naim-session-token");
      header_token.has_value()) {
    return header_token;
  }
  if (const auto cookie_token = FindCookieValue(request, "naim.sid");
      cookie_token.has_value()) {
    return cookie_token;
  }
  return FindBearerToken(request);
}

bool RunCommand(const std::string &command) {
  const int rc = std::system(command.c_str());
  return rc == 0;
}

std::string EscapeShellArg(const std::string &value) {
  std::string escaped = "'";
  for (char ch : value) {
    if (ch == '\'') {
      escaped += "'\\''";
    } else {
      escaped.push_back(ch);
    }
  }
  escaped.push_back('\'');
  return escaped;
}

bool IsLoopbackAddress(const std::string &address) {
  return address == "127.0.0.1" || address == "::1";
}

bool IsTrustedProxyAddress(const std::string &address) {
  const char *trust_proxy_headers = std::getenv("NAIM_TRUST_PROXY_HEADERS");
  if (trust_proxy_headers == nullptr ||
      (std::string(trust_proxy_headers) != "1" &&
       LowercaseCopy(trust_proxy_headers) != "true")) {
    return false;
  }
  if (IsLoopbackAddress(address) || address.rfind("10.", 0) == 0 ||
      address.rfind("192.168.", 0) == 0) {
    return true;
  }
  if (address.rfind("172.", 0) != 0) {
    return false;
  }
  const auto second_dot = address.find('.', 4);
  if (second_dot == std::string::npos) {
    return false;
  }
  try {
    const int second_octet = std::stoi(address.substr(4, second_dot - 4));
    return second_octet >= 16 && second_octet <= 31;
  } catch (...) {
    return false;
  }
}

std::string RequestScheme(const HttpRequest &request);

// A system key has no user owner, so it acts as a synthetic service user.
// A key owned by a disabled user, or a key whose owner role does not allow
// the scope, does not authenticate.
std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AccessKeyPrincipal(naim::ControllerStore &store,
                   const naim::ServiceAccountRecord &account,
                   const std::string &required_scope) {
  const auto scopes = json::parse(account.scopes_json, nullptr, false);
  if (!scopes.is_array() ||
      std::find(scopes.begin(), scopes.end(), required_scope) == scopes.end()) {
    return std::nullopt;
  }
  auto user = store.LoadUserById(account.owner_user_id);
  if (!user.has_value() && account.owner_user_id == 0) {
    naim::UserRecord system_user;
    system_user.id = 0;
    system_user.username = account.name;
    system_user.role = "service";
    user = std::move(system_user);
  }
  if (!user.has_value() || user->disabled ||
      (account.owner_user_id > 0 &&
       !naim::controller::OwnerRoleAllowsScope(user->role, required_scope))) {
    return std::nullopt;
  }
  store.TouchServiceAccount(account.id, UtcNowSqlTimestamp());
  naim::AuthSessionRecord session;
  session.token_hash = account.token_hash;
  session.user_id = account.owner_user_id;
  session.session_kind = "service";
  session.plane_name = account.plane_name;
  session.expires_at = account.expires_at;
  session.created_at = account.created_at;
  session.last_used_at = account.last_used_at;
  session.principal_id = account.id;
  return std::make_pair(*std::move(user), std::move(session));
}

std::string RequestHostHeader(const HttpRequest &request) {
  if (IsTrustedProxyAddress(request.remote_address)) {
    if (const auto forwarded = FindHeaderString(request, "x-forwarded-host");
        forwarded.has_value()) {
      return *forwarded;
    }
  }
  if (const auto host = FindHeaderString(request, "host"); host.has_value()) {
    return *host;
  }
  return "127.0.0.1:18081";
}

std::string RequestOriginHeader(const HttpRequest &request) {
  const std::string scheme = RequestScheme(request);
  return scheme + "://" + RequestHostHeader(request);
}

std::string HostWithoutPort(const std::string &host_header) {
  if (host_header.empty()) {
    return host_header;
  }
  if (host_header.front() == '[') {
    const auto close = host_header.find(']');
    return close == std::string::npos ? host_header
                                      : host_header.substr(1, close - 1);
  }
  const auto colon = host_header.find(':');
  return colon == std::string::npos ? host_header
                                    : host_header.substr(0, colon);
}

std::string RequestScheme(const HttpRequest &request) {
  if (!IsTrustedProxyAddress(request.remote_address)) {
    return "http";
  }
  if (const auto forwarded = FindHeaderString(request, "x-forwarded-proto");
      forwarded.has_value()) {
    const auto first = TrimCopy(forwarded->substr(0, forwarded->find(',')));
    if (!first.empty()) {
      return LowercaseCopy(first);
    }
  }
  if (const auto forwarded = FindHeaderString(request, "forwarded");
      forwarded.has_value()) {
    const std::string lowered = LowercaseCopy(*forwarded);
    const auto proto_pos = lowered.find("proto=");
    if (proto_pos != std::string::npos) {
      const auto value_begin = proto_pos + 6;
      const auto value_end = lowered.find_first_of(";,\t ", value_begin);
      const auto value =
          TrimCopy(lowered.substr(value_begin, value_end - value_begin));
      if (!value.empty()) {
        return value;
      }
    }
  }
  if (const auto forwarded = FindHeaderString(request, "x-forwarded-ssl");
      forwarded.has_value()) {
    if (LowercaseCopy(TrimCopy(*forwarded)) == "on") {
      return "https";
    }
  }
  if (const auto forwarded = FindHeaderString(request, "x-forwarded-port");
      forwarded.has_value()) {
    if (TrimCopy(*forwarded) == "443") {
      return "https";
    }
  }
  return "http";
}

} // namespace

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthSupportService::AuthenticateControllerUserSession(
    naim::ControllerStore &store, const HttpRequest &request,
    const std::optional<std::string> &session_kind) const {
  if (request.mcp_identity) {
    const auto user = store.LoadUserById(request.mcp_identity->owner_user_id);
    if (!user || user->disabled) return std::nullopt;
    naim::AuthSessionRecord principal;
    principal.user_id = user->id;
    principal.session_kind = "mcp";
    principal.principal_id = request.mcp_identity->key_id;
    return std::make_pair(*user, principal);
  }
  const auto token = FindControllerSessionToken(request);
  if (!token.has_value()) {
    return std::nullopt;
  }
  const auto session =
      store.LoadActiveAuthSession(naim::ComputeSha256Hex(*token), session_kind);
  if (!session.has_value()) {
    return std::nullopt;
  }
  const auto user = store.LoadUserById(session->user_id);
  if (!user.has_value() || user->disabled) {
    return std::nullopt;
  }
  store.TouchAuthSession(session->token_hash, UtcNowSqlTimestamp());
  return std::make_pair(*user, *session);
}

std::optional<naim::UserRecord> AuthSupportService::RequireControllerAdminUser(
    naim::ControllerStore &store, const HttpRequest &request) const {
  const auto session = AuthenticateControllerUserSession(store, request);
  if (!session.has_value() || session->first.role != "admin") {
    return std::nullopt;
  }
  return session->first;
}

bool AuthSupportService::HasActiveAccessKey(naim::ControllerStore &store,
                                            const HttpRequest &request) const {
  const auto token = FindControllerSessionToken(request);
  return token.has_value() && naim::controller::IsAccessKeyToken(*token) &&
         store.LoadActiveServiceAccountByTokenHash(naim::ComputeSha256Hex(*token))
             .has_value();
}

void AuthSupportService::RevokeControllerSession(
    naim::ControllerStore &store, const HttpRequest &request) const {
  const auto token = FindControllerSessionToken(request);
  if (token.has_value() && !naim::controller::IsAccessKeyToken(*token)) {
    store.RevokeAuthSession(naim::ComputeSha256Hex(*token),
                            UtcNowSqlTimestamp());
  }
}

std::string
AuthSupportService::ResolveWebAuthnRpId(const HttpRequest &request) const {
  if (const auto env = GetEnvString("NAIM_WEBAUTHN_RP_ID"); env.has_value()) {
    return *env;
  }
  return HostWithoutPort(RequestHostHeader(request));
}

std::string
AuthSupportService::ResolveWebAuthnOrigin(const HttpRequest &request) const {
  if (const auto env = GetEnvString("NAIM_WEBAUTHN_ORIGIN"); env.has_value()) {
    return *env;
  }
  return RequestOriginHeader(request);
}

std::string AuthSupportService::ResolveWebAuthnRpName() const {
  return GetEnvString("NAIM_WEBAUTHN_RP_NAME").value_or("naim-node");
}

std::string AuthSupportService::ResolvePublicBasePath() const {
  const std::string raw =
      TrimCopy(GetEnvString("NAIM_PUBLIC_BASE_PATH").value_or("/"));
  if (raw.empty() || raw == "/") {
    return "";
  }
  std::string normalized = raw.front() == '/' ? raw : "/" + raw;
  while (normalized.size() > 1 && normalized.back() == '/') {
    normalized.pop_back();
  }
  return normalized == "/" ? "" : normalized;
}

std::string AuthSupportService::BuildPublicPath(const std::string &path) const {
  const std::string base = ResolvePublicBasePath();
  std::string normalized = path.empty() ? "/" : path;
  if (normalized.front() != '/') {
    normalized.insert(normalized.begin(), '/');
  }
  if (base.empty()) {
    return normalized;
  }
  if (normalized == base || normalized.rfind(base + "/", 0) == 0) {
    return normalized;
  }
  return base + normalized;
}

std::string
AuthSupportService::BuildRegistrationUrl(const HttpRequest &request,
                                         const std::string &token) const {
  return ResolveWebAuthnOrigin(request) + BuildPublicPath("/register/" + token);
}

json AuthSupportService::RunWebAuthnHelper(const std::string &action,
                                           const json &payload) const {
  return naim::controller::auth::WebAuthnService().Run(action, payload);
}

std::string
AuthSupportService::SessionCookieHeader(const std::string &token,
                                        const HttpRequest &request) const {
  std::string value =
      "naim.sid=" + token + "; Path=" +
      (ResolvePublicBasePath().empty() ? "/" : ResolvePublicBasePath()) +
      "; HttpOnly; SameSite=Strict";
  if (RequestScheme(request) == "https") {
    value += "; Secure";
  }
  return value;
}

std::string
AuthSupportService::ClearSessionCookieHeader(const HttpRequest &request) const {
  std::string value =
      "naim.sid=; Path=" +
      (ResolvePublicBasePath().empty() ? "/" : ResolvePublicBasePath()) +
      "; HttpOnly; SameSite=Strict; Expires=Thu, 01 Jan 1970 00:00:00 GMT";
  if (RequestScheme(request) == "https") {
    value += "; Secure";
  }
  return value;
}

bool AuthSupportService::IsSecureRequestTransport(
    const HttpRequest &request) const {
  return RequestScheme(request) == "https" ||
         IsLoopbackAddress(request.remote_address);
}

std::string AuthSupportService::ResolveRequestRemoteAddress(
    const HttpRequest &request) const {
  if (IsTrustedProxyAddress(request.remote_address)) {
    if (const auto forwarded = FindHeaderString(request, "x-forwarded-for");
        forwarded.has_value()) {
      return TrimCopy(forwarded->substr(0, forwarded->find(',')));
    }
    if (const auto real_ip = FindHeaderString(request, "x-real-ip");
        real_ip.has_value()) {
      return TrimCopy(*real_ip);
    }
  }
  return request.remote_address;
}

std::string AuthSupportService::CreateControllerSession(
    naim::ControllerStore &store, int user_id, const std::string &session_kind,
    const std::string &plane_name,
    const std::optional<std::string> &expires_at) const {
  const std::string now = UtcNowSqlTimestamp();
  const std::string token = naim::RandomTokenBase64(32);
  store.InsertAuthSession(naim::AuthSessionRecord{
      naim::ComputeSha256Hex(token),
      user_id,
      session_kind,
      plane_name,
      expires_at.value_or(SqlTimestampAfterSeconds(
          session_kind == "ssh" ? kSshSessionLifetimeSeconds
                                : kBrowserSessionLifetimeSeconds)),
      now,
      "",
      now,
      "",
      0,
  });
  store.UpdateUserLastLoginAt(user_id, now);
  return token;
}

std::string AuthSupportService::BuildSshChallengeMessage(
    const std::string &username, const std::string &plane_name,
    const std::string &challenge_token, const std::string &expires_at) const {
  return "naim-plane-auth\n" + username + "\n" + plane_name + "\n" +
         challenge_token + "\n" + expires_at + "\n";
}

std::string
AuthSupportService::SanitizeTokenForPath(const std::string &value) const {
  std::string out;
  out.reserve(value.size());
  for (unsigned char ch : value) {
    if (std::isalnum(ch) || ch == '-' || ch == '_') {
      out.push_back(static_cast<char>(ch));
    } else {
      out.push_back('_');
    }
  }
  return out;
}

std::string AuthSupportService::ComputeSshPublicKeyFingerprint(
    const std::string &public_key) const {
  const std::filesystem::path temp_dir =
      std::filesystem::temp_directory_path() /
      ("naim-ssh-key-" + SanitizeTokenForPath(naim::RandomTokenBase64(12)));
  std::filesystem::create_directories(temp_dir);
  const std::filesystem::path key_path = temp_dir / "key.pub";
  try {
    {
      std::ofstream out(key_path);
      out << public_key << "\n";
    }
    const std::string command =
        "ssh-keygen -lf " + EscapeShellArg(key_path.string()) + " 2>/dev/null";
    std::array<char, 512> buffer{};
    std::string output;
    FILE *pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) {
      throw std::runtime_error("failed to spawn ssh-keygen for fingerprint");
    }
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) !=
           nullptr) {
      output += buffer.data();
    }
    const int rc = pclose(pipe);
    if (rc != 0 || output.empty()) {
      throw std::runtime_error("ssh-keygen rejected SSH public key");
    }
    std::istringstream input(output);
    std::string bits;
    std::string fingerprint;
    input >> bits >> fingerprint;
    if (fingerprint.empty()) {
      throw std::runtime_error("failed to parse SSH key fingerprint");
    }
    std::filesystem::remove_all(temp_dir);
    return fingerprint;
  } catch (...) {
    std::filesystem::remove_all(temp_dir);
    throw;
  }
}

bool AuthSupportService::VerifySshDetachedSignature(
    const std::string &username, const std::string &public_key,
    const std::string &message, const std::string &signature) const {
  const std::filesystem::path temp_dir =
      std::filesystem::temp_directory_path() /
      ("naim-ssh-verify-" + SanitizeTokenForPath(naim::RandomTokenBase64(12)));
  std::filesystem::create_directories(temp_dir);
  const std::filesystem::path allowed_signers_path =
      temp_dir / "allowed_signers";
  const std::filesystem::path message_path = temp_dir / "message.txt";
  const std::filesystem::path signature_path = temp_dir / "signature.txt";
  try {
    {
      std::ofstream out(allowed_signers_path);
      out << username << " " << public_key << "\n";
    }
    {
      std::ofstream out(message_path);
      out << message;
    }
    {
      std::ofstream out(signature_path);
      out << signature;
    }
    const std::string command =
        "ssh-keygen -Y verify"
        " -f " +
        EscapeShellArg(allowed_signers_path.string()) + " -I " +
        EscapeShellArg(username) + " -n " + EscapeShellArg("naim-plane-auth") +
        " -s " + EscapeShellArg(signature_path.string()) + " < " +
        EscapeShellArg(message_path.string()) + " >/dev/null 2>/dev/null";
    const bool verified = RunCommand(command);
    std::filesystem::remove_all(temp_dir);
    return verified;
  } catch (...) {
    std::filesystem::remove_all(temp_dir);
    throw;
  }
}

std::optional<PendingWebAuthnFlow>
AuthSupportService::LoadPendingWebAuthnFlow(const std::string &flow_id) const {
  std::lock_guard<std::mutex> lock(pending_webauthn_mutex_);
  const auto it = pending_webauthn_flows_.find(flow_id);
  if (it == pending_webauthn_flows_.end()) {
    return std::nullopt;
  }
  return it->second;
}

void AuthSupportService::SavePendingWebAuthnFlow(
    const PendingWebAuthnFlow &flow) const {
  std::lock_guard<std::mutex> lock(pending_webauthn_mutex_);
  InsertBoundedPendingFlow(&pending_webauthn_flows_, flow.flow_id, flow);
}

void AuthSupportService::ErasePendingWebAuthnFlow(
    const std::string &flow_id) const {
  std::lock_guard<std::mutex> lock(pending_webauthn_mutex_);
  pending_webauthn_flows_.erase(flow_id);
}

std::optional<PendingSshChallenge> AuthSupportService::LoadPendingSshChallenge(
    const std::string &challenge_id) const {
  std::lock_guard<std::mutex> lock(pending_ssh_mutex_);
  const auto it = pending_ssh_challenges_.find(challenge_id);
  if (it == pending_ssh_challenges_.end()) {
    return std::nullopt;
  }
  return it->second;
}

void AuthSupportService::SavePendingSshChallenge(
    const PendingSshChallenge &challenge) const {
  std::lock_guard<std::mutex> lock(pending_ssh_mutex_);
  InsertBoundedPendingFlow(
      &pending_ssh_challenges_, challenge.challenge_id, challenge);
}

void AuthSupportService::ErasePendingSshChallenge(
    const std::string &challenge_id) const {
  std::lock_guard<std::mutex> lock(pending_ssh_mutex_);
  pending_ssh_challenges_.erase(challenge_id);
}

LoginLinkRedeemLimiter &AuthSupportService::LoginLinkLimiter() const {
  return login_link_limiter_;
}

void AuthSupportService::CleanupExpiredPendingAuthFlows() const {
  const std::string now = UtcNowSqlTimestamp();
  {
    std::lock_guard<std::mutex> lock(pending_webauthn_mutex_);
    for (auto it = pending_webauthn_flows_.begin();
         it != pending_webauthn_flows_.end();) {
      if (it->second.expires_at < now) {
        it = pending_webauthn_flows_.erase(it);
      } else {
        ++it;
      }
    }
  }
  {
    std::lock_guard<std::mutex> lock(pending_ssh_mutex_);
    for (auto it = pending_ssh_challenges_.begin();
         it != pending_ssh_challenges_.end();) {
      if (it->second.expires_at < now) {
        it = pending_ssh_challenges_.erase(it);
      } else {
        ++it;
      }
    }
  }
}

namespace {
std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthenticateScopedServiceAccount(
    naim::ControllerStore &store, const HttpRequest &request,
    const std::string &required_scope, const std::string& plane_name) {
  const auto token = FindControllerSessionToken(request);
  if (!token.has_value() || !naim::controller::IsAccessKeyToken(*token)) {
    return std::nullopt;
  }
  const auto account =
      store.LoadActiveServiceAccountByTokenHash(naim::ComputeSha256Hex(*token));
  if (!account.has_value() || account->plane_name != plane_name) {
    return std::nullopt;
  }
  return AccessKeyPrincipal(store, *account, required_scope);
}
}  // namespace

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthSupportService::AuthenticateControllerServiceAccount(
    naim::ControllerStore& store, const HttpRequest& request,
    const std::string& required_scope) const {
  return AuthenticateScopedServiceAccount(store, request, required_scope, "");
}

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthSupportService::AuthenticatePlaneServiceAccount(
    naim::ControllerStore& store, const HttpRequest& request,
    const std::string& plane_name, const std::string& required_scope) const {
  if (plane_name.empty()) return std::nullopt;
  return AuthenticateScopedServiceAccount(store, request, required_scope, plane_name);
}

bool AuthSupportService::AuthenticatePlaneOffice(
    naim::ControllerStore &store, const HttpRequest &request,
    const std::string &plane_name) const {
  const auto principal = PlaneRuntimeInteractionPrincipal(store, request, plane_name);
  return principal.has_value() &&
         principal->second.principal_id == "plane-office:" + plane_name;
}

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthSupportService::AuthenticatePlaneRequest(
    naim::ControllerStore &store, const HttpRequest &request,
    const std::string &plane_name) const {
  if (auto runtime = PlaneRuntimeInteractionPrincipal(store, request, plane_name);
      runtime.has_value()) {
    return runtime;
  }
  if (const auto web_session = AuthenticateControllerUserSession(
          store, request, std::optional<std::string>("web"));
      web_session.has_value()) {
    return web_session;
  }
  const auto token = FindControllerSessionToken(request);
  if (!token.has_value()) {
    return std::nullopt;
  }
  const std::string token_hash = naim::ComputeSha256Hex(*token);
  if (naim::controller::IsAccessKeyToken(*token)) {
    const auto account = store.LoadActiveServiceAccountByTokenHash(token_hash);
    if (!account.has_value() ||
        (!account->plane_name.empty() && account->plane_name != plane_name))
      return std::nullopt;
    const auto scopes = json::parse(account->scopes_json, nullptr, false);
    // A managed role key must use the runtime admission path.
    if (!scopes.is_array() ||
        std::any_of(scopes.begin(), scopes.end(), [](const json &scope) {
          return scope.is_string() &&
                 (scope == "agents:invoke" ||
                  scope.get_ref<const std::string &>().starts_with("policies:"));
        })) {
      return std::nullopt;
    }
    return AccessKeyPrincipal(store, *account, "plane:access");
  }
  // Plane-bound service sessions are an earlier form of a plane key. Live
  // plane clients still use them.
  for (const char *session_kind : {"service", "ssh"}) {
    const auto session = store.LoadActiveAuthSession(
        token_hash, std::optional<std::string>(session_kind), plane_name);
    if (!session.has_value()) {
      continue;
    }
    const auto user = store.LoadUserById(session->user_id);
    if (!user.has_value() || user->disabled) {
      return std::nullopt;
    }
    store.TouchAuthSession(session->token_hash, UtcNowSqlTimestamp());
    return std::make_pair(*user, *session);
  }
  const auto secured_session =
      store.LoadActiveSecuredConnectionSession(token_hash, plane_name);
  if (!secured_session.has_value()) {
    return std::nullopt;
  }
  const auto secured_user =
      store.LoadActiveSecuredConnectionUser(secured_session->user_id);
  if (!secured_user.has_value()) {
    return std::nullopt;
  }
  store.TouchSecuredConnectionSession(secured_session->token_hash,
                                      UtcNowSqlTimestamp());
  naim::UserRecord user;
  user.username = secured_user->name;
  user.role = "secured_connection";
  naim::AuthSessionRecord session;
  session.token_hash = secured_session->token_hash;
  session.session_kind = "secured_ssh";
  session.plane_name = secured_session->plane_name;
  session.expires_at = secured_session->expires_at;
  session.created_at = secured_session->created_at;
  session.revoked_at = secured_session->revoked_at;
  session.last_used_at = secured_session->last_used_at;
  return std::make_pair(user, session);
}
