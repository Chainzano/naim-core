#include <chrono>
#include <iostream>
#include <naim/execution/process_session.h>
#include <naim/execution/terminal_screen.h>
#include <naim/execution/workspace_files.h>
#include <stdexcept>
int main() {
  using namespace naim::execution;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-package-check-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root / "project");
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
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  std::cout
      << "Installed package: file effects, VT and provider boundary PASS\n";
}
