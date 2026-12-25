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
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <reproc++/run.hpp>

#include "naim/core/platform_compat.h"
#include "naim/core/windows_private_directory.h"
#endif

#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/auth/webauthn_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/plane_runtime_token.h"

namespace naim::controller {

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

// The interaction runtime of a plane forwards a direct client request to the
// controller with the plane runtime token, so the request gets the plane skill
// index and plane tools. The office service of the plane calls the model with
// the same token. The token is accepted only on the interaction chat routes of
// its plane and only for an interaction or office instance of that plane.
std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
PlaneRuntimeInteractionPrincipal(naim::ControllerStore &store,
                                 const AuthCredentials &credentials,
                                 const std::string &plane_name) {
  const std::string route = "/api/v1/planes/" + plane_name + "/interaction/chat/completions";
  // The office also runs the reflection tools of the plane.
  const bool reflection = credentials.path == "/api/v1/planes/" + plane_name + "/reflection";
  if (credentials.method != "POST" ||
      (credentials.path != route && credentials.path != route + "/stream" &&
       credentials.path != route + "/prepare" && !reflection)) {
    return std::nullopt;
  }
  const auto& bearer = credentials.bearer_token;
  const auto& role = credentials.plane_runtime_role;
  const auto& header_plane = credentials.plane_runtime_plane;
  const auto& instance_name = credentials.plane_runtime_instance;
  const auto& node_name = credentials.plane_runtime_node;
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
FindControllerSessionToken(const AuthCredentials &credentials) {
  if (credentials.session_header_token.has_value()) {
    return credentials.session_header_token;
  }
  if (credentials.session_cookie_token.has_value()) {
    return credentials.session_cookie_token;
  }
  return credentials.bearer_token;
}

#if defined(_WIN32)
std::string ToUtf8Path(const std::filesystem::path &path) {
  const auto utf8 = path.u8string();
  return {reinterpret_cast<const char *>(utf8.data()), utf8.size()};
}

std::string SshKeygenPath() {
  std::array<wchar_t, MAX_PATH> system{};
  const auto size = GetSystemDirectoryW(system.data(), static_cast<UINT>(system.size()));
  if (size == 0 || size >= system.size()) {
    throw std::runtime_error("cannot locate the Windows system directory");
  }
  return ToUtf8Path(std::filesystem::path(system.data()) / L"OpenSSH" / L"ssh-keygen.exe");
}

reproc::options SshKeygenOptions() {
  reproc::options options;
  options.redirect.in.type = reproc::redirect::discard;
  options.redirect.err.type = reproc::redirect::discard;
  options.deadline = std::chrono::seconds(15);
  options.stop.first = {reproc::stop::wait, std::chrono::seconds(15)};
  options.stop.second = {reproc::stop::kill, std::chrono::seconds(3)};
  return options;
}
#else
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
#endif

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
       !OwnerRoleAllowsScope(user->role, required_scope))) {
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

} // namespace

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthSupportService::AuthenticateControllerUserSession(
    naim::ControllerStore &store,
    const AuthCredentials &credentials) const {
  if (credentials.mcp_identity) {
    const auto user = store.LoadUserById(credentials.mcp_identity->owner_user_id);
    if (!user || user->disabled) return std::nullopt;
    naim::AuthSessionRecord principal;
    principal.user_id = user->id;
    principal.session_kind = "mcp";
    principal.principal_id = credentials.mcp_identity->key_id;
    return std::make_pair(*user, principal);
  }
  const auto token = FindControllerSessionToken(credentials);
  if (!token.has_value()) {
    return std::nullopt;
  }
  const auto session =
      store.LoadActiveAuthSession(naim::ComputeSha256Hex(*token));
  if (!session.has_value() || !session->IsPersonal()) {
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
    naim::ControllerStore &store, const AuthCredentials &credentials) const {
  const auto session = AuthenticateControllerUserSession(store, credentials);
  if (!session.has_value() || session->first.role != "admin") {
    return std::nullopt;
  }
  return session->first;
}

bool AuthSupportService::HasActiveAccessKey(naim::ControllerStore &store,
                                            const AuthCredentials &credentials) const {
  const auto token = FindControllerSessionToken(credentials);
  return token.has_value() && IsAccessKeyToken(*token) &&
         store.LoadActiveServiceAccountByTokenHash(naim::ComputeSha256Hex(*token))
             .has_value();
}

void AuthSupportService::RevokeControllerSession(
    naim::ControllerStore &store, const AuthCredentials &credentials) const {
  const auto token = FindControllerSessionToken(credentials);
  if (token.has_value() && !IsAccessKeyToken(*token)) {
    store.RevokeAuthSession(naim::ComputeSha256Hex(*token),
                            UtcNowSqlTimestamp());
  }
}

json AuthSupportService::RunWebAuthnHelper(const std::string &action,
                                           const json &payload) const {
  return auth::WebAuthnService().Run(action, payload);
}

std::string AuthSupportService::CreateControllerSession(
    naim::ControllerStore &store, int user_id, const std::string &session_kind,
    const std::string &plane_name,
    const std::optional<std::string> &expires_at, int ssh_key_id) const {
  const std::string now = UtcNowSqlTimestamp();
  const std::string token = naim::RandomTokenBase64(32);
  const bool inserted = store.InsertAuthSession(naim::AuthSessionRecord{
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
      ssh_key_id,
  });
  if (!inserted) {
    return "";
  }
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
#if defined(_WIN32)
  CreateWindowsPrivateDirectory(temp_dir);
#else
  std::filesystem::create_directories(temp_dir);
#endif
  const std::filesystem::path key_path = temp_dir / "key.pub";
  try {
    {
      std::ofstream out(key_path);
      out << public_key << "\n";
    }
    std::string output;
#if defined(_WIN32)
    const std::vector<std::string> args{SshKeygenPath(), "-lf", ToUtf8Path(key_path)};
    const auto [rc, error] = reproc::run(args, SshKeygenOptions(),
                                         reproc::sink::string(output), reproc::sink::null);
    if (error) {
      throw std::system_error(error, "failed to run Windows OpenSSH ssh-keygen");
    }
#else
    const std::string command =
        "ssh-keygen -lf " + EscapeShellArg(key_path.string()) + " 2>/dev/null";
    std::array<char, 512> buffer{};
    FILE *pipe = popen(command.c_str(), "r");
    if (pipe == nullptr) {
      throw std::runtime_error("failed to spawn ssh-keygen for fingerprint");
    }
    while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) !=
           nullptr) {
      output += buffer.data();
    }
    const int rc = pclose(pipe);
#endif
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
    const std::string &message, const std::string &signature,
    const std::string &signature_namespace) const {
  const std::filesystem::path temp_dir =
      std::filesystem::temp_directory_path() /
      ("naim-ssh-verify-" + SanitizeTokenForPath(naim::RandomTokenBase64(12)));
#if defined(_WIN32)
  CreateWindowsPrivateDirectory(temp_dir);
#else
  std::filesystem::create_directories(temp_dir);
#endif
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
      std::ofstream out(message_path, std::ios::binary);
      out << message;
    }
    {
      std::ofstream out(signature_path);
      out << signature;
    }
#if defined(_WIN32)
    const std::vector<std::string> args{SshKeygenPath(), "-Y", "verify", "-f",
                                        ToUtf8Path(allowed_signers_path), "-I", username, "-n",
                                        signature_namespace, "-s", ToUtf8Path(signature_path)};
    const auto stdin_path = ToUtf8Path(message_path);
    auto options = SshKeygenOptions();
    options.redirect.in.type = reproc::redirect::path_;
    options.redirect.in.path = stdin_path.c_str();
    const auto [rc, error] = reproc::run(args, options, reproc::sink::null, reproc::sink::null);
    const bool verified = !error && rc == 0;
#else
    const std::string command =
        "ssh-keygen -Y verify"
        " -f " +
        EscapeShellArg(allowed_signers_path.string()) + " -I " +
        EscapeShellArg(username) + " -n " + EscapeShellArg(signature_namespace) +
        " -s " + EscapeShellArg(signature_path.string()) + " < " +
        EscapeShellArg(message_path.string()) + " >/dev/null 2>/dev/null";
    const bool verified = RunCommand(command);
#endif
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

std::optional<PendingSshChallenge> AuthSupportService::TakePendingCliChallenge(
    const std::string &challenge_id, bool registration) const {
  std::lock_guard<std::mutex> lock(pending_ssh_mutex_);
  const auto it = pending_ssh_challenges_.find(challenge_id);
  if (it == pending_ssh_challenges_.end() || !it->second.cli ||
      registration != !it->second.registration_hash.empty()) {
    return std::nullopt;
  }
  return std::move(pending_ssh_challenges_.extract(it).mapped());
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
    naim::ControllerStore &store, const AuthCredentials &credentials,
    const std::string &required_scope, const std::string& plane_name) {
  const auto token = FindControllerSessionToken(credentials);
  if (!token.has_value() || !IsAccessKeyToken(*token)) {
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
    naim::ControllerStore& store, const AuthCredentials& credentials,
    const std::string& required_scope) const {
  return AuthenticateScopedServiceAccount(store, credentials, required_scope, "");
}

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthSupportService::AuthenticatePlaneServiceAccount(
    naim::ControllerStore& store, const AuthCredentials& credentials,
    const std::string& plane_name, const std::string& required_scope) const {
  if (plane_name.empty()) return std::nullopt;
  return AuthenticateScopedServiceAccount(store, credentials, required_scope, plane_name);
}

bool AuthSupportService::AuthenticatePlaneOffice(
    naim::ControllerStore &store, const AuthCredentials &credentials,
    const std::string &plane_name) const {
  const auto principal = PlaneRuntimeInteractionPrincipal(store, credentials, plane_name);
  return principal.has_value() &&
         principal->second.principal_id == "plane-office:" + plane_name;
}

std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
AuthSupportService::AuthenticatePlaneRequest(
    naim::ControllerStore &store, const AuthCredentials &credentials,
    const std::string &plane_name) const {
  if (auto runtime = PlaneRuntimeInteractionPrincipal(store, credentials, plane_name);
      runtime.has_value()) {
    return runtime;
  }
  // Resolve the current policy only after the credential has been recognized.
  // Controller accounts and secured users have independent identities.
  const auto permits_session = [&](const std::string* secured_user_id = nullptr) {
    const auto plane = store.LoadDesiredState(plane_name);
    if (!plane || !plane->secured_connection || !plane->secured_connection->enabled) {
      return secured_user_id == nullptr;
    }
    return secured_user_id &&
           std::ranges::contains(plane->secured_connection->user_ids, *secured_user_id);
  };
  if (const auto session = AuthenticateControllerUserSession(store, credentials);
      session.has_value()) {
    return permits_session() ? session : std::nullopt;
  }
  const auto token = FindControllerSessionToken(credentials);
  if (!token || credentials.mcp_identity) {
    return std::nullopt;
  }
  const std::string token_hash = naim::ComputeSha256Hex(*token);
  if (IsAccessKeyToken(*token)) {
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
    const auto principal = AccessKeyPrincipal(store, *account, "plane:access");
    if (principal && account->plane_name.empty() && !permits_session()) {
      return std::nullopt;
    }
    return principal;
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
    if (!user.has_value() || user->disabled || !permits_session()) {
      return std::nullopt;
    }
    store.TouchAuthSession(session->token_hash, UtcNowSqlTimestamp());
    return std::make_pair(*user, *session);
  }
  const auto secured_session =
      store.LoadActiveSecuredConnectionSession(token_hash, plane_name);
  if (!secured_session || !permits_session(&secured_session->user_id)) {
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

}  // namespace naim::controller
