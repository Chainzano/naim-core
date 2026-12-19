#include "naim/controller/app/controller_app.h"

#include "naim/api/server/controller_main_includes.h"
#include "naim/api/settings/control_node_settings_loader.h"
#include "naim/controller/app/controller_composition_root.h"
#include "naim/controller/app/remote_controller_cli_service.h"
#include "naim/settings/environment.h"

#include "naim/control/auth/access_keys.h"
#include "naim/control/auth/installation_grants.h"
#include "naim/control/auth/plane_service_tokens.h"
#include "naim/control/auth/registration_invites.h"
#include "naim/control/auth/training_operators.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/interaction/service_conversation_admin_service.h"
#include "naim/control/training/training_controller_link.h"
#include "naim/control/training/training_executor_contract.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

#include <nlohmann/json.hpp>
#include <sstream>
#include <utility>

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
  AccessKeys keys(store);
  if (action == "revoke") {
    const auto account = keys.Revoke(*name, AuditActor::LocalCommand());
    std::cout << json{{"id", account.id},
                      {"name", account.name},
                      {"revoked_at", account.revoked_at},
                      {"status", "revoked"}}
                     .dump()
              << '\n';
    return 0;
  }
  if (action != "issue")
    throw std::runtime_error("use: access-key issue|list|revoke");
  const auto scopes = cli_.scopes();
  const auto secret_file = cli_.secret_file();
  if (!scopes.has_value() || !secret_file.has_value())
    throw std::runtime_error("--scopes and --secret-file are required");
  const auto key = AccessKeys::Make(
      {*name, *scopes, cli_.plane().value_or(""),
       cli_.expires_at().value_or("2099-12-31 23:59:59")});
  WriteOwnerOnlyFile(*secret_file, key.secret);
  naim::ServiceAccountRecord stored;
  try {
    stored = keys.Save(key, cli_.ensure(), AuditActor::LocalCommand());
  } catch (...) {
    std::error_code ignored;
    std::filesystem::remove(*secret_file, ignored);
    throw;
  }
  auto payload = AccessKeyMetadata(stored);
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
      const auto links = ControlNodeSettingsLoader(naim::Environment::OfProcess()).Links();
      const auto [invite, token] =
          RegistrationInvites(store, links).Create(creator->id, lifetime);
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
      if (!InstallationGrants::IsFingerprint(*plan_fingerprint))
        throw std::runtime_error(
            "--plan-fingerprint must be a lowercase SHA-256 hex digest");
      const int expires_in =
          cli_.expires_in().value_or(InstallationGrants::kMaxLifetimeSeconds);
      if (expires_in < InstallationGrants::kMinLifetimeSeconds ||
          expires_in > InstallationGrants::kMaxLifetimeSeconds)
        throw std::runtime_error("--expires-in must be between 300 and 3600");
      const auto public_key_pem = ReadRequiredFile(*node_public_key_file);
      const auto new_grant = InstallationGrants::Make(
          {*plan_fingerprint, public_key_pem,
           json::parse(ReadRequiredFile(*accounts_file)), expires_in});
      const auto &grant = new_grant.record;
      naim::ControllerStore store(ResolveDbPath(db_arg));
      store.Initialize();
      InstallationGrants(store).Save(new_grant, AuditActor::LocalCommand());
      const auto payload =
          json{{"schema", "naim.installation-grant.v1"},
               {"id", grant.id},
               {"plan_fingerprint", grant.plan_fingerprint},
               {"node_key_fingerprint", grant.node_key_fingerprint},
               {"accounts", json::parse(grant.account_manifest_json)},
               {"expires_at", ControllerTimeSupport::FormatApiUtcTimestamp(
                                  grant.expires_at)},
               {"token", new_grant.token},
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
    if (const auto address = RemoteControllerCliService::FindAddress(cli_)) {
      return RemoteControllerCliService(*address).ExecuteCommand(command, cli_);
    }

    const std::string db_path = ResolveDbPath(db_arg);
    const auto environment = naim::Environment::OfProcess();
    const ControlNodeSettingsLoader loader(environment);
    auto settings = loader.Load();
    if (command == "serve" || command == "show-telemetry-health") {
      settings.control.telemetry = loader.Telemetry();
    }
    // These commands only read the files of a bundle.
    const bool needs_database = command != "validate-bundle" && command != "preview-bundle";
    if (needs_database && std::filesystem::exists(db_path)) {
      naim::ControllerStore store(db_path);
      store.Initialize();
      store.SaveMissingRetention(settings.control.retention);
    }
    const ControllerRequestSupport request_support;
    ControllerCompositionRoot composition_root(
        db_path, request_support.ResolveArtifactsRoot(
                     cli_.artifacts_root(),
                     (std::filesystem::path("var") / "artifacts").string()),
        std::move(settings));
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
