#pragma once

#include <string>
#include <utility>
#include <vector>

namespace naim::controller {

// A command of the old command line that calls an operation of a controller.
struct RemoteCommand {
  // How the command prints a successful answer.
  enum class Output {
    // The JSON, with the field "_http_status" in an object. The command ends with 0 also
    // after an error of the controller. Scripts can depend on it.
    kWithStatus,
    kJson,
    // The text of the field "output", and the exit code of "exit_code".
    kAction,
  };

  std::string operation;
  Output output = Output::kJson;
  // The option that gives the path argument "id". Empty: no argument.
  std::string id_option = {};
  // The fields of the query and the options that give their values. A missing
  // option gives an empty value, which the controller ignores.
  std::vector<std::pair<std::string, std::string>> query = {};
  // As "query", but for the body. A missing option gives no field.
  std::vector<std::pair<std::string, std::string>> body = {};
  // In the order of the checks.
  std::vector<std::string> required = {};
};

}  // namespace naim::controller
