#include "naim/runtime/browsing/process_support.h"

#include <cstdlib>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) try {
  if (argc != 1) {
    if (argc != 3 || std::getenv("NAIM_PARENT_TEST") || !std::getenv("NAIM_CHILD_TEST") ||
        std::string_view(argv[1]) != "space & quote\"" || std::string_view(argv[2]) != "tail") {
      return 2;
    }
    std::cout << "captured" << std::flush;
    std::cerr << "error";
    return 17;
  }
  if (_putenv_s("NAIM_PARENT_TEST", "private") != 0) {
    return 1;
  }
  naim::browsing::CommandRequest request;
  request.args = {std::filesystem::absolute(argv[0]).string(), "space & quote\"", "tail"};
  request.clear_environment = true;
  request.environment = {{"NAIM_CHILD_TEST", "ok"}};
  for (const bool merge : {false, true}) {
    request.merge_stderr_into_stdout = merge;
    const auto result = naim::browsing::RunCommandCapture(request);
    if (result.exit_code != 17 || result.output != (merge ? "capturederror" : "captured")) {
      std::cerr << "Child output or exit status does not match: " << result.exit_code
                << " " << result.output << '\n';
      return 1;
    }
  }
  request.args.back().clear();
  try {
    naim::browsing::RunCommandCapture(request);
  } catch (const std::invalid_argument&) {
    return 0;
  }
  return 1;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
