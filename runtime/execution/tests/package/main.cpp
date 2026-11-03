#include <chrono>
#include <iostream>
#include <naim/execution/baseline_store.h>
#include <naim/execution/process_client.h>
#include <naim/execution/process_session.h>
#include <naim/execution/terminal_screen.h>
#include <naim/execution/workspace_files.h>
#include <stdexcept>
#if defined(NAIM_PACKAGE_HAS_HANDS)
#include <naim/execution/local_hands.h>
#include <naim/execution/workspace_owner.h>
#include <unistd.h>
#endif
int main() {
  using namespace naim::execution;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-package-check-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root / "project");
  std::filesystem::permissions(root, std::filesystem::perms::owner_all);
  try {
    WorkspaceFiles files(root / "project", root / "state", "package-principal",
                         {});
    const auto before = files.Read("sample.txt");
    const auto saved =
        files.Save("sample.txt", {"installed-check-0001", before.revision,
                                  "exact bytes\r\n", true});
    if (saved.effect != FileSaveEffect::Applied ||
        files.Read("sample.txt").bytes != "exact bytes\r\n")
      throw std::runtime_error("Installed file owner failed");
    const TaskFile captured(root / "project", "sample.txt", {});
    const auto sha = captured.content_sha256(1024);
    BaselineStore baselines(std::filesystem::canonical(root) / "baselines");
    baselines.Capture(captured, sha, captured.size());
    if (baselines.Read(sha, captured.size(), 1024) != "exact bytes\r\n")
      throw std::runtime_error("Installed compressed baseline failed");
    TerminalScreen screen(2, 8);
    screen.Feed("ok");
    if (screen.Frame().cells[0].text != U"o")
      throw std::runtime_error("Installed VT failed");
    ProcessLaunch launch;
    bool selected = false;
    launch.transport_factory = [&](const ProcessLaunch &,
                                   ProcessOutputObserver) {
      selected = true;
      return std::unique_ptr<ProcessTransport>{};
    };
    try {
      ProcessSession session(launch);
      throw std::logic_error("Empty transport accepted");
    } catch (const std::runtime_error &) {
    }
    if (!selected)
      throw std::runtime_error("Installed provider interface failed");
    const auto observed = wait_for_process(
        [](const auto &operation, const Json &request) {
          if (operation != "process_wait")
            throw std::runtime_error("Unexpected installed observation");
          return Json{{"status", "ok"},
                      {"waitTimedOut", false},
                      {"session",
                       {{"sessionId", request.at("sessionId")},
                        {"operationId", "installed-operation"},
                        {"taskId", "installed-task"},
                        {"ownerScope", "installed-scope"},
                        {"disposition", "finished"}}}};
        },
        "installed-session-0001", std::chrono::milliseconds::zero());
    if (observed.at("waitObservation").at("ownerCalls") != 1)
      throw std::runtime_error("Installed process observation failed");
#if defined(NAIM_PACKAGE_HAS_HANDS)
    const auto endpoint = std::filesystem::canonical(root) / "rpc";
    LocalHandsServer server(
        endpoint, ::geteuid(), "fixture-binding",
        [](const auto &, const Json &request) { return request; });
    LocalHandsClient client(endpoint, ::geteuid(), "fixture-binding");
    if (client.Call("echo", {{"installed", true}}, std::chrono::seconds(2)) !=
        Json{{"installed", true}})
      throw std::runtime_error("Installed local execution transport failed");
    const auto real_root = std::filesystem::canonical(root);
    WorkspaceOwnerConfig owner_config;
    owner_config.endpoint = real_root / "owner";
    owner_config.head_uid = ::geteuid();
    owner_config.tasks.private_state = real_root / "owner-state";
    owner_config.tasks.runtime_root = real_root / "owner-rpc";
    owner_config.tasks.bindings_directory = real_root / "owner-bindings";
    owner_config.tasks.service_executable = "/missing/native-owner";
    owner_config.tasks.sandbox_launcher = "/missing/sandbox";
    owner_config.sources.push_back({"/client/project", real_root / "project"});
    WorkspaceOwnerServer owner(owner_config);
    WorkspaceOwnerClient owner_client(owner_config.endpoint, ::geteuid());
    if (owner_client
            .Call("installed-user", "/client/project", "scope_bind",
                  Json::object(), "", false, std::chrono::seconds(2))
            .at("status") != "unavailable")
      throw std::runtime_error("Installed workspace owner route failed");
#endif
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  std::cout << "Installed package: file effects, VT, compressed baselines and "
               "provider boundary PASS\n";
}
