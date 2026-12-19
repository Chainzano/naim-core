#pragma once

#include <map>
#include <functional>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/control/infra/controller_action.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/plane/controller_state_service.h"
#include "naim/control/plane/dashboard_service.h"
#include "naim/control/plane/plane_mutation_service.h"
#include "naim/control/plane/plane_registry_service.h"
#include "naim/control/settings/control_settings.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class PlaneHttpSupport final {
 public:
  using PlaneKnowledgeVaultRequestFn = std::function<std::optional<HttpResponse>(
      const std::string& db_path,
      const naim::controller::RoutedRequest& request,
      const std::string& plane_name)>;

  PlaneHttpSupport(
      const naim::controller::ControllerRequestSupport& request_support,
      const naim::controller::PlaneMutationService& plane_mutation_service,
      const naim::controller::PlaneRegistryService& plane_registry_service,
      const naim::controller::ControllerStateService& controller_state_service,
      const naim::controller::DashboardService& dashboard_service,
      const ControlSettings& settings,
      int stale_after_seconds,
      PlaneKnowledgeVaultRequestFn plane_knowledge_vault_request = {});

  HttpResponse build_json_response(
      int status_code,
      const nlohmann::json& payload,
      const std::map<std::string, std::string>& headers) const;
  nlohmann::json parse_json_request_body(const HttpRequest& request) const;
  std::optional<std::string> find_query_string(
      const HttpRequest& request,
      const std::string& key) const;
  std::optional<int> find_query_int(
      const HttpRequest& request,
      const std::string& key) const;
  std::string resolve_artifacts_root(
      const std::optional<std::string>& artifacts_root_arg,
      const std::string& fallback_artifacts_root) const;
  nlohmann::json build_controller_action_payload(
      const naim::controller::ControllerActionResult& result) const;
  naim::controller::ControllerActionResult upsert_plane_state_action(
      const std::string& db_path,
      const std::string& desired_state_json,
      const std::string& artifacts_root,
      const std::optional<std::string>& plane_name,
      const std::string& source,
      std::optional<int> expected_generation) const;
  naim::controller::ControllerActionResult start_plane_action(
      const std::string& db_path,
      const std::string& plane_name) const;
  naim::controller::ControllerActionResult stop_plane_action(
      const std::string& db_path,
      const std::string& plane_name) const;
  naim::controller::ControllerActionResult restart_plane_action(
      const std::string& db_path,
      const std::string& plane_name) const;
  nlohmann::json validate_plane_state(
      const std::string& db_path,
      const std::string& desired_state_json,
      const std::string& artifacts_root,
      const std::optional<std::string>& plane_name,
      const std::string& source) const;
  naim::controller::ControllerActionResult delete_plane_action(
      const std::string& db_path,
      const std::string& plane_name) const;
  const naim::controller::PlaneMutationService& plane_mutation_service() const;
  const ControlSettings& settings() const { return settings_; }
  int default_stale_after_seconds() const;
  const naim::controller::PlaneRegistryService* plane_registry_service() const;
  const naim::controller::ControllerStateService* controller_state_service() const;
  const naim::controller::DashboardService* dashboard_service() const;
  std::optional<HttpResponse> handle_plane_knowledge_vault_request(
      const std::string& db_path,
      const naim::controller::RoutedRequest& request,
      const std::string& plane_name) const;

 private:
  const naim::controller::ControllerRequestSupport& request_support_;
  const naim::controller::PlaneMutationService& plane_mutation_service_;
  const naim::controller::PlaneRegistryService& plane_registry_service_;
  const naim::controller::ControllerStateService& controller_state_service_;
  const naim::controller::DashboardService& dashboard_service_;
  const ControlSettings& settings_;
  int stale_after_seconds_;
  PlaneKnowledgeVaultRequestFn plane_knowledge_vault_request_;
};

}  // namespace naim::controller
