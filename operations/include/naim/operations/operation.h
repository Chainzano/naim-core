#pragma once

#include <optional>
#include <string>
#include <vector>

#include "naim/operations/operation_field.h"

namespace naim::operations {

// One capability of the platform and its HTTP route.
struct Operation {
  // For example "planes.start".
  std::string name;
  // An MCP key has permissions for each module. The name can start with
  // another word: storage.policy.read is in the module "training".
  std::string module;
  // "*": all methods.
  std::string method;
  // A part in braces is an argument, for example "/api/v1/planes/{id}". The
  // last part "{path*}" is the rest of the path, which can be empty: another
  // service defines the routes below this prefix.
  std::string path;
  std::string description;
  // false: the operation only reads.
  bool apply = false;
  bool body = false;
  // false: the operation also works without its body.
  bool body_required = true;
  // The smallest revision that the body can name. Empty: the body has no
  // revision.
  std::optional<int> revision = std::nullopt;
  std::vector<OperationField> fields = {};
  // The fields of the query that the handler reads. A value that the body can
  // have is only in the fields of the body. An operation with the part
  // "{path*}" has none here: the other service defines them.
  std::vector<OperationField> query = {};
  // Text for the argument {id}.
  std::string id_help = {};
  // For information: the access key scopes that the handler of the route asks
  // for. "*": each key, also for a public route. Empty: no access key opens
  // the route. The handler checks the access and the combination of the
  // scopes, not this table.
  std::vector<std::string> scopes = {};
  // true: the answer is a stream of server-sent events.
  bool stream = false;
  // The name or the data of the event that ends the stream. Empty: the stream
  // has no end, so the controller ends it only when it stops.
  std::string last_event = {};
  // Why MCP does not offer the operation. Empty: MCP offers it.
  std::string mcp_exclusion = {};
};

}  // namespace naim::operations
