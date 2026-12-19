#include "naim/controller/app/controller_app.h"

#include "naim/controller/app/controller_composition_root.h"
#include "naim/controller/app/controller_main_includes.h"

#include "naim/control/auth/plane_service_tokens.h"
#include "naim/control/auth/registration_invites.h"
#include "naim/control/auth/service_account_scopes.h"
#include "naim/control/auth/training_operators.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/interaction/service_conversation_admin_service.h"
#include "naim/control/training/training_controller_link.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

#include <nlohmann/json.hpp>
#include <ranges>
#include <set>
#include <sstream>

namespace naim::controller {

namespace {

using nlohmann::json;

std::string ReadRequiredFile(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open())
    throw std::runtime_error("failed to read file '" + path.string() + "'");
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

bool ValidServiceAccountName(std::string_view value) {
  return !value.empty() && value.size() <= 128 &&
         std::ranges::all_of(value, [](unsigned char item) {
           return std::isalnum(item) || item == '.' || item == '_' ||
                  item == ':' || item == '-';
         });
}

json NormalizeInstallationAccounts(const json &value) {
  if (!value.is_array() || value.empty() || value.size() > 16)
    throw std::runtime_error(
        "accounts manifest must contain between 1 and 16 entries");
  std::set<std::string> names;
  json normalized = json::array();
  for (const auto &entry : value) {
    if (!entry.is_object())
      throw std::runtime_error("accounts manifest entries must be objects");
    const auto name = entry.value("name", "");
    const auto plane_name = entry.value("plane_name", "");
    if (!ValidServiceAccountName(name) || !names.insert(name).second)
      throw std::runtime_error(
          "account names must be valid and unique in the manifest");
    const auto scopes = entry.value("scopes", json::array());
    if (!scopes.is_array() || scopes.empty())
      throw std::runtime_error("each account must define at least one scope");
    std::set<std::string> unique_scopes;
    for (const auto &scope : scopes) {
      if (!scope.is_string() ||
          !ServiceAccountScopes().contains(scope.get<std::string>()))
        throw std::runtime_error(
            "accounts manifest contains an unsupported scope");
      unique_scopes.insert(scope.get<std::string>());
    }
    normalized.push_back(
        {{"name", name},
         {"plane_name", plane_name},
         {"scopes", unique_scopes},
         {"expires_at",
          entry.value("expires_at",
                      ControllerTimeSupport::SqlTimestampAfterSeconds(
                          90 * 24 * 60 * 60))}});
  }
  return normalized;
}

void WriteOwnerOnlyFile(const std::filesystem::path &path,
                        const std::string &content) {
  if (std::filesystem::exists(path))
    throw std::runtime_error("refusing to overwrite output file '" +
                             path.string() + "'");
  if (!path.parent_path().empty())
    std::filesystem::create_directories(path.parent_path());
  const auto temporary = path.string() + ".tmp-" +
                         naim::ComputeSha256Hex(naim::RandomTokenBase64(16))
                             .substr(0, 12);
  try {
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output.is_open())
      throw std::runtime_error("failed to create output file '" + temporary +
                               "'");
    std::filesystem::permissions(
        temporary,
        std::filesystem::perms::owner_read |
            std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace);
    output << content << '\n';
    output.close();
    if (!output)
      throw std::runtime_error("failed to write output file '" + temporary +
                               "'");
    std::filesystem::rename(temporary, path);
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(temporary, ignored);
    throw;
  }
}

json AccessKeyMetadata(const naim::ServiceAccountRecord &account) {
  return json{{"id", account.id},
              {"name", account.name},
              {"owner_user_id", account.owner_user_id > 0
                                    ? json(account.owner_user_id)
                                    : json(nullptr)},
              {"plane_name", account.plane_name},
              {"scopes", json::parse(account.scopes_json, nullptr, false)},
              {"expires_at", account.expires_at},
              {"created_at", account.created_at},
              {"last_used_at", account.last_used_at.empty()
                                   ? json(nullptr)
                                   : json(account.last_used_at)}};
}

} // namespace

ControllerApp::ControllerApp(int argc, char **argv) : cli_(argc, argv) {}

// The bearer token that the controller sends to a plane service
// (skills.programs.services, ctx operation service.get). issue writes a new
// token only to an owner-only file and to the controller setting; the
// service owner installs the same file. revoke deletes the setting.
int ControllerApp::RunPlaneServiceTokenCommand() {
  const auto action = cli_.Argument(0).value_or("");
  const auto plane = cli_.plane();
  const auto name = cli_.name();
  if (!plane.has_value() || plane->empty() || !name.has_value() || name->empty())
    throw std::runtime_error("--plane and --name are required");
  naim::ControllerStore store(ResolveDbPath(cli_.db()));
  store.Initialize();
  if (!store.LoadPlane(*plane).has_value())
    throw std::runtime_error("plane '" + *plane + "' was not found");
  PlaneServiceTokens tokens(store);
  if (action == "revoke") {
    const bool removed = tokens.Revoke(*plane, *name, AuditActor::LocalCommand());
    std::cout << json{{"plane", *plane}, {"service", *name},
                      {"status", removed ? "revoked" : "absent"}}
                     .dump()
              << '\n';
    return 0;
  }
  if (action != "issue")
    throw std::runtime_error("use: plane-service-token issue|revoke --plane --name");
  const auto secret_file = cli_.secret_file();
  if (!secret_file.has_value())
    throw std::runtime_error("--secret-file is required");
  const auto token = PlaneServiceTokens::NewToken();
  WriteOwnerOnlyFile(*secret_file, token);
  try {
    if (!tokens.Save(*plane, *name, token, AuditActor::LocalCommand()))
      throw std::runtime_error("plane '" + *plane + "' was deleted");
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(*secret_file, ignored);
    throw;
  }
  std::cout << json{{"plane", *plane}, {"service", *name}, {"secret_file", *secret_file},
                    {"status", "issued"}}
                   .dump()
            << '\n';
  return 0;
}

// The secret of a new key goes only to an owner-only file. The command
// output and the database never contain it.
int ControllerApp::RunAccessKeyCommand() {
  const auto action = cli_.Argument(0).value_or("");
  naim::ControllerStore store(ResolveDbPath(cli_.db()));
  store.Initialize();
  if (action == "list") {
    json items = json::array();
    for (const auto &account : store.LoadServiceAccounts(false)) {
      items.push_back(AccessKeyMetadata(account));
    }
    std::cout << items.dump() << '\n';
    return 0;
  }
  const auto name = cli_.name();
  if (!name.has_value() || name->empty())
    throw std::runtime_error("--name is required");
  if (action == "revoke") {
    const auto account = store.LoadServiceAccountByName(*name);
    if (!account.has_value())
      throw std::runtime_error("access key was not found");
    const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
    if (account->revoked_at.empty() &&
        !store.RevokeServiceAccount(account->id, now))
      throw std::runtime_error("access key could not be revoked");
    std::cout << json{{"id", account->id},
                      {"name", account->name},
                      {"revoked_at", account->revoked_at.empty()
                                         ? now
                                         : account->revoked_at},
                      {"status", "revoked"}}
                     .dump()
              << '\n';
    return 0;
  }
  if (action != "issue")
    throw std::runtime_error("use: access-key issue|list|revoke");
  const auto scopes_text = cli_.scopes();
  const auto secret_file = cli_.secret_file();
  if (!scopes_text.has_value() || !secret_file.has_value())
    throw std::runtime_error("--scopes and --secret-file are required");
  if (name->size() > 128 ||
      !std::ranges::all_of(*name, [](unsigned char item) {
        return std::isalnum(item) || item == '.' || item == '_' ||
               item == ':' || item == '-';
      }))
    throw std::runtime_error("access key name contains unsupported characters");
  json scopes = json::array();
  std::istringstream input(*scopes_text);
  std::string scope;
  while (std::getline(input, scope, ',')) {
    if (!ServiceAccountScopes().contains(scope))
      throw std::runtime_error("unsupported access key scope: " + scope);
    scopes.push_back(scope);
  }
  if (scopes.empty())
    throw std::runtime_error("at least one access key scope is required");
  const auto token = NewAccessKeySecret();
  const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
  naim::ServiceAccountRecord account;
  account.id = "sa-" + naim::ComputeSha256Hex(*name + now + token).substr(0, 24);
  account.name = *name;
  account.token_hash = naim::ComputeSha256Hex(token);
  account.plane_name = cli_.plane().value_or("");
  account.scopes_json = scopes.dump();
  account.expires_at = cli_.expires_at().value_or("2099-12-31 23:59:59");
  WriteOwnerOnlyFile(*secret_file, token);
  try {
    if (cli_.ensure())
      store.UpsertServiceAccount(account);
    else
      store.InsertServiceAccount(account);
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(*secret_file, ignored);
    throw;
  }
  const auto stored = store.LoadServiceAccountByName(account.name);
  if (!stored.has_value())
    throw std::runtime_error("access key was not persisted");
  auto payload = AccessKeyMetadata(*stored);
  payload["secret_file"] = *secret_file;
  payload["ensured"] = cli_.ensure();
  std::cout << payload.dump() << '\n';
  return 0;
}

int ControllerApp::RunServiceConversationsCommand() {
  const auto action = cli_.Argument(0).value_or("");
  if (action != "show" && action != "delete")
    throw std::runtime_error("use: service-conversations show|delete");
  const auto plane = cli_.plane().value_or("");
  const auto account_id = cli_.service_account().value_or("");
  if (plane.empty() || account_id.empty())
    throw std::runtime_error("--plane and --service-account are required");
  const auto expected_sessions = cli_.expected_sessions();
  if (action == "delete" && !expected_sessions.has_value())
    throw std::runtime_error(
        "--expected-sessions must be a whole number of 1 or more; use "
        "service-conversations show to get it");

  const auto db_path = ResolveDbPath(cli_.db());
  naim::ControllerStore store(db_path);
  store.Initialize();
  const ServiceConversationAdminService service;
  const auto payload =
      action == "show" ? service.Show(store, plane, account_id)
                       : service.Delete(store, db_path, plane, account_id,
                                        *expected_sessions, AuditActor::LocalCommand());
  std::cout << payload.dump() << '\n';
  return 0;
}

int ControllerApp::Run() {
  if (!cli_.HasCommand()) {
    cli_.PrintUsage(std::cout);
    return 1;
  }

  const std::string &command = cli_.command();
  try {
    const auto db_arg = cli_.db();
    if (command == "issue-registration-invite") {
      if (!cli_.name() || !cli_.output_file())
        throw std::runtime_error(
            "--name <admin-user> and --output are required");
      const int lifetime = cli_.expires_in().value_or(900);
      if (lifetime < 300 || lifetime > 3600)
        throw std::runtime_error(
            "--expires-in must be between 300 and 3600 seconds");
      naim::ControllerStore store(ResolveDbPath(db_arg));
      store.Initialize();
      const auto creator = store.LoadUserByUsername(*cli_.name());
      if (!creator || creator->role != "admin")
        throw std::runtime_error(
            "Select an existing administrator as the invitation owner");
      const auto token = NewRegistrationInviteToken();
      const auto invite = store.CreateRegistrationInvite(
          creator->id, naim::ComputeSha256Hex(token),
          ControllerTimeSupport::SqlTimestampAfterSeconds(lifetime));
      try {
        WriteOwnerOnlyFile(
            *cli_.output_file(),
            json{{"token", token}, {"expires_at", invite.expires_at}}.dump(2));
      } catch (...) {
        store.RevokeRegistrationInvite(
            invite.id, ControllerTimeSupport::UtcNowSqlTimestamp());
        throw;
      }
      store.InsertAuthAuditEvent({0, "registration_invite.create", "success",
                                  creator->id, "", "local-cli",
                                  json{{"invite_id", invite.id}}.dump(), ""});
      std::cout << json{{"id", invite.id},
                        {"output", *cli_.output_file()},
                        {"expires_at", invite.expires_at}}
                       .dump()
                << '\n';
      return 0;
    }
    if (command == "grant-training-operator" ||
        command == "revoke-training-operator") {
      if (!cli_.name())
        throw std::runtime_error("--name is required");
      naim::ControllerStore store(ResolveDbPath(db_arg));
      store.Initialize();
      const auto user = store.LoadUserByUsername(*cli_.name());
      const bool enabled = command == "grant-training-operator";
      if (!user ||
          !TrainingOperators(store).Set(*user, enabled, AuditActor::LocalCommand()))
        throw std::runtime_error(
            "Select an existing ordinary user or training operator");
      std::cout << json{{"username", user->username},
                        {"role", TrainingOperators::RoleName(enabled)}}
                       .dump()
                << '\n';
      return 0;
    }
    if (command == "training-controller-identity" ||
        command == "list-training-controllers" ||
        command == "approve-training-controller" ||
        command == "revoke-training-controller" ||
        command == "check-training-controller") {
      const auto database = ResolveDbPath(db_arg);
      naim::ControllerStore store(database);
      store.Initialize();
      TrainingControllerLink link(database);
      json output;
      if (command == "training-controller-identity") output = link.PublicIdentity();
      else if (command == "list-training-controllers") output = link.Peers();
      else if (command == "check-training-controller") {
        if (!cli_.fingerprint()) throw std::runtime_error("--fingerprint is required");
        output = link.Exchange(*cli_.fingerprint(), {{"action", "capabilities"}}).at("payload");
        if (output.contains("error")) throw std::runtime_error(output.at("error").get<std::string>());
        store.UpsertControllerSetting("training.controller-capabilities." + *cli_.fingerprint(), output.dump());
      } else {
        const auto actor = cli_.name() ? store.LoadUserByUsername(*cli_.name()) : std::nullopt;
        if (!actor || actor->role != "admin")
          throw std::runtime_error("--name must select an existing administrator for the approval audit");
        if (command == "approve-training-controller") {
          if (!cli_.manifest() || std::filesystem::file_size(*cli_.manifest()) > 65536)
            throw std::runtime_error("--manifest must select an approval smaller than 64 KiB");
          output = link.Approve(json::parse(ReadRequiredFile(*cli_.manifest())), actor->username);
        } else {
          if (!cli_.fingerprint()) throw std::runtime_error("--fingerprint is required");
          link.Revoke(*cli_.fingerprint(), actor->username);
          output = {{"revoked", true}};
        }
      }
      std::cout << output.dump() << '\n';
      return 0;
    }
    if (command == "register-training-executor") {
      if (!cli_.manifest())
        throw std::runtime_error("--manifest is required");
      if (std::filesystem::file_size(*cli_.manifest()) > 1024 * 1024)
        throw std::runtime_error("Executor descriptions must be smaller than 1 MiB");
      const auto manifest = ValidateTrainingExecutor(
          json::parse(ReadRequiredFile(*cli_.manifest())));
      naim::ControllerStore store(ResolveDbPath(db_arg));
      store.Initialize();
      auto registry = TrainingExecutors(store);
      const auto current =
          std::find_if(registry.begin(), registry.end(), [&](const json &item) {
            return item.at("id") == manifest.at("id");
          });
      if (current == registry.end() && registry.size() >= 100)
        throw std::runtime_error("The executor registry is full");
      if (current == registry.end())
        registry.push_back(manifest);
      else
        *current = manifest;
      store.UpsertControllerSetting("training.executors.v1", registry.dump());
      store.InsertAuthAuditEvent({0, "training_executor.register", "success", 0,
                                  manifest.at("id"), "local-cli",
                                  json{{"image", manifest.at("image")},
                                       {"version", manifest.at("version")}}
                                      .dump(),
                                  ""});
      std::cout << json{{"executor", manifest.at("id")},
                        {"image", manifest.at("image")},
                        {"status", "registered"}}
                       .dump()
                << '\n';
      return 0;
    }
    if (command == "issue-installation-grant") {
      const auto plan_fingerprint = cli_.plan_fingerprint();
      const auto node_public_key_file = cli_.node_public_key_file();
      const auto accounts_file = cli_.accounts_file();
      const auto output_file = cli_.output_file();
      if (!plan_fingerprint.has_value() || !node_public_key_file.has_value() ||
          !accounts_file.has_value() || !output_file.has_value())
        throw std::runtime_error(
            "--plan-fingerprint, --node-public-key, --accounts, and --output "
            "are required");
      if (plan_fingerprint->size() != 64 ||
          !std::ranges::all_of(*plan_fingerprint, [](unsigned char item) {
            return std::isdigit(item) || (item >= 'a' && item <= 'f');
          }))
        throw std::runtime_error(
            "--plan-fingerprint must be a lowercase SHA-256 hex digest");
      const int expires_in = cli_.expires_in().value_or(3600);
      if (expires_in < 300 || expires_in > 3600)
        throw std::runtime_error("--expires-in must be between 300 and 3600");
      const auto public_key_pem = ReadRequiredFile(*node_public_key_file);
      const auto accounts = NormalizeInstallationAccounts(
          json::parse(ReadRequiredFile(*accounts_file)));
      (void)naim::EncryptForRsaPublicKeyPem(
          "{}", public_key_pem, "naim-installation-grant-validation");

      const auto token =
          "naim_ig_" + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
      naim::InstallationGrantRecord grant;
      grant.id = "ig-" + naim::ComputeSha256Hex(token).substr(0, 24);
      grant.token_hash = naim::ComputeSha256Hex(token);
      grant.plan_fingerprint = *plan_fingerprint;
      grant.node_public_key_pem = public_key_pem;
      grant.node_key_fingerprint = naim::ComputeSha256Hex(public_key_pem);
      grant.account_manifest_json = accounts.dump();
      grant.expires_at =
          ControllerTimeSupport::SqlTimestampAfterSeconds(expires_in);
      const auto db_path = ResolveDbPath(db_arg);
      naim::ControllerStore store(db_path);
      store.Initialize();
      store.InsertInstallationGrant(grant);
      store.InsertAuthAuditEvent(
          {0,
           "installation_grant.create",
           "success",
           0,
           grant.id,
           "local-cli",
           json{{"plan_fingerprint", grant.plan_fingerprint},
                {"node_key_fingerprint", grant.node_key_fingerprint}}
               .dump(),
           ""});
      const auto payload =
          json{{"schema", "naim.installation-grant.v1"},
               {"id", grant.id},
               {"plan_fingerprint", grant.plan_fingerprint},
               {"node_key_fingerprint", grant.node_key_fingerprint},
               {"accounts", accounts},
               {"expires_at", ControllerTimeSupport::FormatApiUtcTimestamp(
                                  grant.expires_at)},
               {"token", token},
               {"token_visible_once", true}};
      try {
        WriteOwnerOnlyFile(*output_file, payload.dump(2));
      } catch (...) {
        (void)store.RevokeInstallationGrant(
            grant.id, ControllerTimeSupport::UtcNowSqlTimestamp());
        throw;
      }
      std::cout << json{{"id", grant.id},
                        {"output", *output_file},
                        {"expires_at", payload.at("expires_at")},
                        {"status", "created"}}
                       .dump()
                << '\n';
      return 0;
    }
    if (command == "access-key") {
      return RunAccessKeyCommand();
    }
    if (command == "plane-service-token") {
      return RunPlaneServiceTokenCommand();
    }
    if (command == "service-conversations") {
      return RunServiceConversationsCommand();
    }
    const auto controller_target =
        ResolveControllerTarget(cli_.controller(), db_arg);
    RemoteControllerCliService remote_controller_cli_service;
    if (controller_target.has_value()) {
      return remote_controller_cli_service.ExecuteCommand(
          ParseControllerEndpointTarget(*controller_target), command, cli_);
    }

    const std::string db_path = ResolveDbPath(db_arg);
    const ControllerRequestSupport request_support;
    ControllerCompositionRoot composition_root(
        db_path, request_support.ResolveArtifactsRoot(
                     cli_.artifacts_root(),
                     (std::filesystem::path("var") / "artifacts").string()));
    ControllerCli controller_cli = composition_root.BuildCli(cli_);

    if (const auto result = controller_cli.TryRun(); result.has_value()) {
      return *result;
    }
  } catch (const std::exception &error) {
    std::cerr << "error: " << error.what() << "\n";
    return 1;
  }

  cli_.PrintUsage(std::cout);
  return 1;
}

std::string
ControllerApp::ResolveDbPath(const std::optional<std::string> &db_arg) {
  if (db_arg.has_value()) {
    return *db_arg;
  }
  return (std::filesystem::path("var") / "controller.sqlite").string();
}

} // namespace naim::controller
