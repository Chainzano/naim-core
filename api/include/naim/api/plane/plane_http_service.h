#pragma once

#include <functional>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/api/plane/plane_http_support.h"
#include "naim/control/office/plane_office_settings_service.h"
#include "naim/control/plane/plane_desired_state_request_parser.h"
#include "naim/control/skills/plane_skill_catalog_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

class PlaneHttpService {
 public:
  // The items of models.list.
  using ModelLibraryItemsFn = std::function<nlohmann::json(const std::string& db_path)>;

  PlaneHttpService(
      PlaneHttpSupport support,
      naim::controller::PlaneSkillCatalogService plane_skill_catalog_service);

  // A template with a model reads the model library.
  void SetModelLibrary(ModelLibraryItemsFn model_library_items);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;

  const naim::controller::PlaneSkillCatalogService& skill_catalog() const {
    return plane_skill_catalog_service_;
  }

 private:
  using Action = HttpResponse (PlaneHttpService::*)(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  enum class SkillsAction { kList, kPackage, kRead, kAttach, kUpdate, kDetach };

  HttpResponse ReadState(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse ReadDashboard(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse ListPlanes(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse CreatePlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse ReadPlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse ReplacePlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse PatchPlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse DeletePlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse ReadPlaneDashboard(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  static std::optional<naim::PlaneRecord> FindPlane(const std::string& db_path,
                                                    const std::string& plane_name);
  HttpResponse PlaneNotFound(const std::string& plane_name) const;
  HttpResponse StartPlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse StopPlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse RestartPlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse ValidatePlane(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse ReadPlaneSchema(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse ReadPlaneTemplate(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse AddOfficeAllowRule(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse UpdateOfficeWorkOrder(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  using OfficeChange = decltype(&naim::controller::PlaneOfficeSettingsService::AddAllowRule);
  HttpResponse ChangeOffice(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request,
      OfficeChange change) const;
  HttpResponse HandleSkills(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse HandleReflection(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse HandleOffice(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse HandleWebGateway(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse HandleVoiceListener(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse HandleVoiceMaker(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse HandleApp(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  HttpResponse HandleKnowledgeVault(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const naim::controller::RoutedRequest& request) const;
  // Saves the desired state of the request body for the plane.
  HttpResponse ApplyDesiredState(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const std::string& plane_name,
      const HttpRequest& request) const;

  PlaneHttpSupport support_;
  naim::controller::PlaneSkillCatalogService plane_skill_catalog_service_;
  PlaneDesiredStateRequestParser request_parser_;
  ModelLibraryItemsFn model_library_items_;
};
