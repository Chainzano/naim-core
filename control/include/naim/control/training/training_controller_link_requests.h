#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// Administrator requests of /api/v1/training/controller-links: list, identity,
// approval, check and revoke. The signed exchange is in the API library.
class TrainingControllerLinkRequests final {
public:
  static constexpr const char *kRoot = "/api/v1/training/controller-links";

  static std::optional<HttpResponse> Handle(const std::string &database,
                                            const HttpRequest &request);

private:
  static HttpResponse Reply(int status, const nlohmann::json &value);
};

} // namespace naim::controller
