#include "naim/execution/process_session.h"

#include <atomic>
#include <csignal>
#include <iostream>
#include <random>
#include <stdexcept>
#include <sys/resource.h>
#include <thread>

using namespace std::chrono_literals;
int main(int argc, char **argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--writer") {
    std::cout << std::string(256000, 'x') << std::flush;
    std::this_thread::sleep_for(50ms);
    std::cout << "completed despite storage error\n" << std::flush;
    return 23;
  }
  const auto root =
      std::filesystem::temp_directory_path() /
      ("maglev-storage-failure-" + std::to_string(std::random_device{}()));
  if (!std::filesystem::create_directory(root))
    throw std::runtime_error("temporary directory collision");
  try {
    // This dedicated test process changes only its own file-size limit.
    rlimit limit{};
    if (::getrlimit(RLIMIT_FSIZE, &limit) < 0)
      throw std::runtime_error("could not read file-size limit");
    limit.rlim_cur = 512;
    if (::setrlimit(RLIMIT_FSIZE, &limit) < 0)
      throw std::runtime_error("could not set file-size limit");
    ::signal(SIGXFSZ, SIG_IGN);
    {
      naim::execution::ProcessLaunch launch;
      launch.executable = std::filesystem::canonical(argv[0]);
      launch.arguments = {"--writer"};
      launch.working_directory = root;
      launch.output_path = root / "output";
      std::atomic<std::size_t> observed = 0;
      naim::execution::ProcessSession process(launch, [&](std::string_view bytes) {
        observed += bytes.size();
        return std::string{};
      });
      const auto state = process.Wait(5s);
      if (state.exit_code != 23 || !state.output_closed ||
          state.output_error.empty() || observed < 256000)
        throw std::runtime_error(
            "storage failure changed process lifetime or lost its error");
      bool rejected = false;
      try {
        process.Read(0, 1024);
      } catch (const std::exception &) {
        rejected = true;
      }
      if (!rejected)
        throw std::runtime_error(
            "failed log returned potentially overwritten bytes");
    }
    std::filesystem::remove_all(root);
    std::cout << "output storage failure keeps real process outcome: PASS\n";
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
}
