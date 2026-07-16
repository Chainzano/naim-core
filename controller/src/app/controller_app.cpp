#include "app/controller_app.h"

#include "app/controller_composition_root.h"
#include "app/controller_main_includes.h"

#include "app/controller_time_support.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

namespace naim::controller {

ControllerApp::ControllerApp(int argc, char **argv) : cli_(argc, argv) {}

int ControllerApp::Run() {
  if (!cli_.HasCommand()) {
    cli_.PrintUsage(std::cout);
    return 1;
  }

  const std::string &command = cli_.command();
  try {
    const auto db_arg = cli_.db();
    if (command == "issue-service-account") {
      const auto name = cli_.name();
      const auto scopes_text = cli_.scopes();
      if (!name.has_value() || name->empty() || !scopes_text.has_value())
        throw std::runtime_error("--name and --scopes are required");
      if (name->size() > 128 ||
          !std::ranges::all_of(*name, [](unsigned char item) {
            return std::isalnum(item) || item == '.' || item == '_' ||
                   item == ':' || item == '-';
          }))
        throw std::runtime_error(
            "service-account name contains unsupported characters");
      static const std::set<std::string> allowed{
          "controller:read",        "model-library:write", "planes:write",
          "service-accounts:write", "hostd:write",         "knowledge:write",
          "skills:write",           "plane:access"};
      nlohmann::json scopes = nlohmann::json::array();
      std::istringstream input(*scopes_text);
      std::string scope;
      while (std::getline(input, scope, ',')) {
        if (!allowed.contains(scope))
          throw std::runtime_error("unsupported service-account scope: " +
                                   scope);
        scopes.push_back(scope);
      }
      if (scopes.empty())
        throw std::runtime_error(
            "at least one service-account scope is required");
      const auto db_path = ResolveDbPath(db_arg);
      naim::ControllerStore store(db_path);
      store.Initialize();
      const auto token =
          "naim_sa_" + naim::ComputeSha256Hex(naim::RandomTokenBase64(48));
      const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
      naim::ServiceAccountRecord account;
      account.id =
          "sa-" + naim::ComputeSha256Hex(*name + now + token).substr(0, 24);
      account.name = *name;
      account.token_hash = naim::ComputeSha256Hex(token);
      account.plane_name = cli_.plane().value_or("");
      account.scopes_json = scopes.dump();
      account.expires_at = cli_.expires_at().value_or("2099-12-31 23:59:59");
      account.last_used_at = "";
      if (cli_.ensure())
        store.UpsertServiceAccount(account);
      else
        store.InsertServiceAccount(account);
      const auto stored = store.LoadServiceAccountByName(account.name);
      if (!stored.has_value())
        throw std::runtime_error("service account was not persisted");
      std::cout << nlohmann::json{{"id", stored->id},
                                  {"name", account.name},
                                  {"plane_name", account.plane_name},
                                  {"scopes", scopes},
                                  {"expires_at", account.expires_at},
                                  {"token", token},
                                  {"ensured", cli_.ensure()},
                                  {"token_visible_once", true}}
                       .dump()
                << '\n';
      return 0;
    }
    if (command == "revoke-service-account") {
      const auto name = cli_.name();
      if (!name.has_value() || name->empty())
        throw std::runtime_error("--name is required");
      const auto db_path = ResolveDbPath(db_arg);
      naim::ControllerStore store(db_path);
      store.Initialize();
      const auto account = store.LoadServiceAccountByName(*name);
      if (!account.has_value())
        throw std::runtime_error("service account was not found");
      const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
      if (account->revoked_at.empty() &&
          !store.RevokeServiceAccount(account->id, now))
        throw std::runtime_error("service account could not be revoked");
      std::cout << nlohmann::json{{"id", account->id},
                                  {"name", account->name},
                                  {"revoked_at", account->revoked_at.empty()
                                                     ? now
                                                     : account->revoked_at},
                                  {"status", "revoked"}}
                       .dump()
                << '\n';
      return 0;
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
