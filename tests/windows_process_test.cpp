#include "naim/runtime/browsing/process_support.h"

#include <cstdlib>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
  if (argc == 3) {
    if (std::getenv("NAIM_PARENT_TEST") || !std::getenv("NAIM_CHILD_TEST") ||
        std::string_view(argv[1]) != "space & quote\"" || *argv[2] != '\0') {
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
  request.args = {std::filesystem::absolute(argv[0]).string(), "space & quote\"", ""};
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
  return 0;
}
