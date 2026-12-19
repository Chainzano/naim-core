#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/controller_http_route_handler.h"
#include "naim/control/settings/controller_node_names.h"

namespace naim::controller {

class ICampusOfficeClient;

// The campus actions: GET /api/v1/campus/inbox, the bulk decisions and
// answers of the inbox, and the rollouts of the order desk. The router lets
// only an administrator send a POST to these paths.
class CampusHttpService final : public IControllerHttpRouteHandler {
 public:
  explicit CampusHttpService(const ControllerNodeNames& nodes) : nodes_(nodes) {}

  std::optional<HttpResponse> TryHandle(const std::string& db_path,
                                        const std::string& default_artifacts_root,
                                        const RoutedRequest& request) const override;

 private:
  using Action = HttpResponse (*)(const std::string& db_path, const ICampusOfficeClient& offices,
                                  const RoutedRequest& request);

  // The inbox uses the same age limit of host observations as the campus.
  static constexpr int kStaleAfterSeconds = 300;

  static HttpResponse ListInbox(const std::string& db_path, const ICampusOfficeClient& offices,
                                 const RoutedRequest& request);
  static HttpResponse Approve(const std::string& db_path, const ICampusOfficeClient& offices,
                               const RoutedRequest& request);
  static HttpResponse Answer(const std::string& db_path, const ICampusOfficeClient& offices,
                              const RoutedRequest& request);
  static HttpResponse ListRollouts(const std::string& db_path, const ICampusOfficeClient& offices,
                                    const RoutedRequest& request);
  static HttpResponse CreateRollout(const std::string& db_path, const ICampusOfficeClient& offices,
                                     const RoutedRequest& request);
  static HttpResponse ControlRollout(const std::string& db_path, const ICampusOfficeClient& offices,
                                      const RoutedRequest& request);
  // Names the methods of the path.
  static HttpResponse WrongMethod(const RoutedRequest& request);
  // The planes that have an office.
  static std::set<std::string> OfficePlanes(const std::string& db_path);
  static HttpResponse Json(int status_code, const nlohmann::json& payload);
  static HttpResponse Error(int status_code, const std::string& code, const std::string& message,
                            const nlohmann::json& details = nullptr);
  static nlohmann::json Body(const HttpRequest& request);
  static std::int64_t NowMs();

  const ControllerNodeNames& nodes_;
};

}  // namespace naim::controller
