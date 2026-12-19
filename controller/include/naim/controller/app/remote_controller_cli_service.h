#pragma once

#include <map>
#include <optional>
#include <string>

#include "naim/client/client_request.h"
#include "naim/client/client_response.h"
#include "naim/controller/app/controller_command_line.h"
#include "naim/controller/app/remote_command.h"

namespace naim::controller {

// The commands of naim-controller that work on the controller at an address,
// and not on a local database.
class RemoteControllerCliService final {
 public:
  explicit RemoteControllerCliService(std::string address);

  // The address of --controller, of NAIM_CONTROLLER or of the file
  // naim/controller in the configuration folder of the user. A local database
  // (--db) comes first: then there is no address.
  static std::optional<std::string> FindAddress(const ControllerCommandLine& cli);

  // Gives the exit code. The credential comes from the environment. Throws
  // ClientRequestError or ClientTransportError, or an exception for an option
  // that is not a number.
  int ExecuteCommand(const std::string& name, const ControllerCommandLine& cli) const;

 private:
  static const std::map<std::string, RemoteCommand>& Commands();
  // The options with a value. Throws if a number is wrong.
  static std::map<std::string, std::string> Options(const ControllerCommandLine& cli);
  // The text of the first wrong or missing option. Empty: all are correct.
  static std::string FindWrongOption(const std::string& name, const RemoteCommand& command,
                                     const std::map<std::string, std::string>& options);
  static client::ClientRequest Request(const RemoteCommand& command,
                                       const std::map<std::string, std::string>& options);
  static int Print(const RemoteCommand& command, const client::ClientResponse& response);
  static std::optional<std::string> ReadAddressFile();

  std::string address_;
};

}  // namespace naim::controller
