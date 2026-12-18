#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/api/http/controller_http_route_handler.h"

namespace naim::controller {

class ICampusOfficeClient;

// The campus actions: GET /api/v1/campus/inbox, the bulk decisions and
// answers of the inbox, and the rollouts of the order desk. The router lets
// only an administrator send a POST to these paths.
class CampusHttpService final : public IControllerHttpRouteHandler {
 public:
  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const std::string& default_artifacts_root,
                                        const HttpRequest& request) const override;

 private:
  static constexpr std::string_view kInboxPath = "/api/v1/campus/inbox";
  static constexpr std::string_view kRolloutsPath = "/api/v1/campus/rollouts";
  // The inbox uses the same age limit of host observations as the campus.
  static constexpr int kStaleAfterSeconds = 300;

  static HttpResponse Inbox(const std::string& db_path, const ICampusOfficeClient& offices,
                            const HttpRequest& request);
  static HttpResponse Rollouts(const std::string& db_path, const ICampusOfficeClient& offices,
                               const HttpRequest& request);
  // The planes that have an office.
  static std::set<std::string> OfficePlanes(const std::string& db_path);
  static HttpResponse Json(int status_code, const nlohmann::json& payload);
  static HttpResponse Error(int status_code, const std::string& code, const std::string& message,
                            const nlohmann::json& details = nullptr);
  static nlohmann::json Body(const HttpRequest& request);
  static std::int64_t NowMs();
};

}  // namespace naim::controller
