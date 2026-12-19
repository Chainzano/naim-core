#pragma once

#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include "naim/http/controller_endpoint_target.h"

namespace naim::controller {

// A request that the node of a runtime sends to a port of its own loopback
// address.
struct RuntimeProxyRequest {
  ControllerEndpointTarget target;
  std::string method;
  std::string path;
  std::string body;
  std::vector<std::pair<std::string, std::string>> headers;
  // The rule of the node for the request, for example "skills".
  std::string policy;
  // The plane of the runtime, for a rule of the node that needs it.
  std::string plane_name;
  // The queue entry: "runtime-http-proxy:<queue_name>:<request_id>".
  std::string queue_name;
  std::string request_id;
  // What the request is for, in the messages and the error codes.
  std::string subject;
  // For the assignment that the request replaces. Empty: made from `subject`.
  std::string superseded_message;
  // The body can have bytes that are not text.
  bool binary_body = false;
  // The caller wants the body of a chunked answer without the chunk sizes.
  bool decode_chunks = false;
  std::chrono::milliseconds timeout{0};

  // An ID that no other request has: "<prefix>-<time>".
  static std::string MakeId(const std::string& prefix);
};

}  // namespace naim::controller
