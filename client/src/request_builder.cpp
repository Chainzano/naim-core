#include "naim/client/request_builder.h"

#include <algorithm>
#include <format>
#include <ranges>

#include "naim/client/client_request_error.h"
#include "naim/operations/operation_input_schema.h"
#include "naim/operations/operation_registry.h"
#include "naim/operations/route_table.h"

namespace naim::client {

using operations::Operation;

HttpCall RequestBuilder::Build(const ClientRequest& request) {
  const auto* operation = operations::OperationRegistry::Find(request.operation);
  if (operation == nullptr) {
    throw ClientRequestError("Unknown operation '" + request.operation + "'.");
  }
  HttpCall call{.method = Method(*operation, request), .target = Path(*operation, request)};
  // For example the id "redeem" of a login link is the name of another route.
  const auto match = operations::RouteTable::Instance().Match(call.method, call.target);
  if (!match || !std::ranges::contains(match->route->operations, operation)) {
    Refuse(*operation, "the arguments give the path of another route");
  }
  call.target += Query(*operation, request);
  call.body = Body(*operation, call.method, request);
  call.timeout = request.timeout;
  call.subject_id = Subject(*operation, request);
  call.last_event = operation->last_event;
  return call;
}

std::string RequestBuilder::Method(const Operation& operation, const ClientRequest& request) {
  if (operation.method != "*") {
    if (!request.method.empty()) {
      Refuse(operation, "the operation has a fixed method");
    }
    return operation.method;
  }
  for (const auto* method : {"GET", "POST", "PUT", "PATCH", "DELETE"}) {
    if (request.method == method) {
      return method;
    }
  }
  Refuse(operation, "the method must be GET, POST, PUT, PATCH or DELETE");
}

std::string RequestBuilder::Path(const Operation& operation, const ClientRequest& request) {
  auto path = operation.path;
  auto unused = request.arguments;
  for (const auto& pattern : operations::OperationInputSchema::PathArguments(operation.path)) {
    const bool rest = pattern.ends_with('*');
    const auto name = rest ? pattern.substr(0, pattern.size() - 1) : pattern;
    const auto argument = unused.extract(name);
    if (argument.empty()) {
      Refuse(operation, "the argument '" + name + "' is missing");
    }
    std::string text;
    if (!rest) {
      text = PathPart(operation, name, argument.mapped());
    } else {
      for (const auto part : std::views::split(argument.mapped(), '/')) {
        text += (text.empty() ? "" : "/") + PathPart(operation, name, std::string_view(part));
      }
    }
    const auto token = "{" + pattern + "}";
    path.replace(path.find(token), token.size(), text);
  }
  if (path.ends_with('/')) {
    // The rest of the path is empty.
    path.pop_back();
  }
  if (!unused.empty()) {
    Refuse(operation, "the path has no argument '" + unused.begin()->first + "'");
  }
  return path;
}

std::string RequestBuilder::Query(const Operation& operation, const ClientRequest& request) {
  // Another service defines the query of a forwarded path.
  if (!operation.path.contains("{path*}")) {
    for (const auto& [name, value] : request.query) {
      if (!std::ranges::contains(operation.query, name, &operations::OperationField::name)) {
        Refuse(operation, "the query has no field '" + name + "'");
      }
    }
    for (const auto& field : operation.query) {
      if (field.required &&
          !std::ranges::contains(request.query, field.name,
                                 &std::pair<std::string, std::string>::first)) {
        Refuse(operation, "the query field '" + field.name + "' is missing");
      }
    }
  }
  std::string query;
  for (const auto& [name, value] : request.query) {
    query += (query.empty() ? "?" : "&") + Encode(name) + "=" + Encode(value);
  }
  return query;
}

std::optional<std::string> RequestBuilder::Body(const Operation& operation,
                                                const std::string& method,
                                                const ClientRequest& request) {
  const auto need = [&](const std::string& field) {
    if (!request.body || !request.body->contains(field)) {
      Refuse(operation, "the body has no field '" + field + "'");
    }
  };
  if (operation.revision) {
    need("revision");
  }
  for (const auto& field : operation.fields) {
    if (field.required) {
      need(field.name);
    }
  }
  if (!request.body) {
    return std::nullopt;
  }
  if (method == "GET") {
    Refuse(operation, "a GET request has no body");
  }
  try {
    return request.body->dump();
  } catch (const nlohmann::json::type_error&) {
    // The text of this error has a part of the body.
    Refuse(operation, "the body has text that is not UTF-8");
  }
}

std::optional<std::string> RequestBuilder::Subject(const Operation& operation,
                                                   const ClientRequest& request) {
  if (!request.subject_id) {
    return std::nullopt;
  }
  // The rule of the controller. It would also remove a space at the start or
  // the end, and then the request would be for another person.
  const auto& subject = *request.subject_id;
  const bool control = std::ranges::any_of(
      subject, [](const unsigned char letter) { return letter < 0x20 || letter == 0x7f; });
  if (subject.empty() || subject.size() > 256 || control || subject.front() == ' ' ||
      subject.back() == ' ') {
    Refuse(operation,
           "the subject must have 1 to 256 bytes, no control character and no space at its ends");
  }
  return subject;
}

std::string RequestBuilder::PathPart(const Operation& operation, const std::string& name,
                                     std::string_view value) {
  if (value.empty() || value == "." || value == "..") {
    Refuse(operation, "the argument '" + name + "' is not a part of a path");
  }
  return Encode(value);
}

std::string RequestBuilder::Encode(std::string_view text) {
  std::string encoded;
  for (const unsigned char letter : text) {
    const bool plain = (letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z') ||
                       (letter >= '0' && letter <= '9') ||
                       std::string_view("-_.~:").contains(static_cast<char>(letter));
    encoded += plain ? std::string(1, static_cast<char>(letter)) : std::format("%{:02X}", letter);
  }
  return encoded;
}

void RequestBuilder::Refuse(const Operation& operation, const std::string& reason) {
  throw ClientRequestError(operation.name + ": " + reason + ".");
}

}  // namespace naim::client
