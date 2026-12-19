#include "naim/http/http_message_support.h"

#include <iostream>

#include "naim/http/controller_network_manager.h"
#include "naim/http/controller_request_context.h"
#include "naim/http/invalid_json_body.h"

namespace naim::controller {

using nlohmann::json;

std::optional<std::string> HttpMessageSupport::FindQueryString(const HttpRequest& request,
                                                               const std::string& key) {
  const auto it = request.query_params.find(key);
  if (it == request.query_params.end() || it->second.empty()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<int> HttpMessageSupport::FindQueryInt(const HttpRequest& request,
                                                    const std::string& key) {
  const auto value = FindQueryString(request, key);
  if (!value.has_value()) {
    return std::nullopt;
  }
  return std::stoi(*value);
}

HttpResponse HttpMessageSupport::BuildJsonResponse(
    int status_code, const json &payload,
    const std::map<std::string, std::string> &headers) {
  json enriched = payload;
  if (enriched.is_object()) {
    if (!enriched.contains("api_version")) {
      enriched["api_version"] = "v1";
    }
    const HttpRequest *current_request =
        ControllerRequestContext::Current();
    if (current_request != nullptr && !enriched.contains("request")) {
      enriched["request"] = {
          {"path", current_request->path},
          {"method", current_request->method},
      };
    }
    if (status_code >= 400) {
      if (!enriched.contains("error") || !enriched.at("error").is_object()) {
        json error{
            {"code", enriched.value("status", "error")},
            {"message",
             enriched.value("message", ControllerNetworkManager::ReasonPhrase(
                                           status_code))},
        };
        if (enriched.contains("details")) {
          error["details"] = enriched["details"];
        }
        enriched["error"] = error;
      } else {
        if (!enriched["error"].contains("code")) {
          enriched["error"]["code"] = enriched.value("status", "error");
        }
        if (!enriched["error"].contains("message")) {
          enriched["error"]["message"] = enriched.value(
              "message", ControllerNetworkManager::ReasonPhrase(status_code));
        }
      }
      if (status_code >= 500) {
        std::string internal_message;
        if (enriched.contains("error") && enriched.at("error").is_object()) {
          internal_message = enriched.at("error").value("message", "");
        }
        if (internal_message.empty()) {
          internal_message = enriched.value(
              "message", ControllerNetworkManager::ReasonPhrase(status_code));
        }
        if (internal_message.size() > 512) {
          internal_message.resize(512);
          internal_message += "...";
        }
        const HttpRequest *failed_request =
            ControllerRequestContext::Current();
        std::cerr << "controller internal HTTP error status=" << status_code;
        if (failed_request != nullptr) {
          std::cerr << " method=" << failed_request->method
                    << " path=" << failed_request->path;
        }
        std::cerr << " message=" << internal_message << '\n';
        enriched["error"]["message"] =
            ControllerNetworkManager::ReasonPhrase(status_code);
        enriched["error"].erase("details");
      }
      enriched["status"] = "error";
      enriched.erase("message");
      enriched.erase("details");
      enriched.erase("path");
      enriched.erase("method");
    }
  }
  return HttpResponse{status_code, "application/json", enriched.dump(),
                      headers};
}

json HttpMessageSupport::ParseJsonBody(const HttpRequest& request) {
  if (request.body.empty()) {
    return json::object();
  }
  auto body = json::parse(request.body, nullptr, false);
  if (body.is_discarded()) {
    throw InvalidJsonBody();
  }
  return body;
}

HttpResponse HttpMessageSupport::BuildFailureResponse(const HttpRequest& request,
                                                      const std::exception& error) {
  const bool invalid_body = dynamic_cast<const InvalidJsonBody*>(&error) != nullptr;
  return BuildJsonResponse(invalid_body ? 400 : 500,
                           {{"status", invalid_body ? "bad_request" : "internal_error"},
                            {"message", error.what()},
                            {"path", request.path}});
}

}  // namespace naim::controller
