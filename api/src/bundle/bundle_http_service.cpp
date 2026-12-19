#include "naim/api/bundle/bundle_http_service.h"

#include <utility>

#include "naim/api/http/route_actions.h"

namespace naim::controller {

using nlohmann::json;

BundleHttpService::BundleHttpService(
    const naim::controller::IBundleCliService& bundle_cli_service,
    naim::controller::ControllerRequestSupport request_support)
    : bundle_cli_service_(bundle_cli_service),
      request_support_(std::move(request_support)) {}

HttpResponse BundleHttpService::BuildJsonResponse(
    int status_code,
    const json& payload,
    const std::map<std::string, std::string>& headers) const {
  return HttpResponse{status_code, "application/json", payload.dump(), headers};
}

std::optional<std::string> BundleHttpService::FindQueryString(
    const HttpRequest& request,
    const std::string& key) const {
  const auto it = request.query_params.find(key);
  if (it == request.query_params.end() || it->second.empty()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<HttpResponse> BundleHttpService::HandleRequest(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const naim::controller::RoutedRequest& request) const {
  static const naim::controller::RouteActions<Action> actions{
      {"bundles.validate", &BundleHttpService::Validate},
      {"bundles.preview", &BundleHttpService::Preview},
      {"bundles.plan", &BundleHttpService::Plan},
      {"bundles.host-plan", &BundleHttpService::PlanHostOps},
      {"bundles.import", &BundleHttpService::Import},
      {"bundles.apply", &BundleHttpService::Apply},
  };
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return actions.HasPath(request)
               ? std::optional(BuildJsonResponse(405, json{{"status", "method_not_allowed"}}))
               : std::nullopt;
  }
  const auto bundle_dir = FindQueryString(request.http(), "bundle");
  if (!bundle_dir.has_value()) {
    return BuildJsonResponse(400,
                             json{{"status", "bad_request"},
                                  {"message", "missing required query parameter 'bundle'"}});
  }
  try {
    return BuildJsonResponse(
        200,
        naim::controller::BuildControllerActionPayload(
            (this->**action)(db_path, default_artifacts_root, *bundle_dir, request.http())));
  } catch (const std::exception& error) {
    return BuildJsonResponse(500,
                             json{{"status", "internal_error"},
                                  {"message", error.what()},
                                  {"path", request.http().path}});
  }
}

naim::controller::ControllerActionResult BundleHttpService::Validate(
    const std::string&,
    const std::string&,
    const std::string& bundle_dir,
    const HttpRequest&) const {
  return bundle_cli_service_.ExecuteValidateBundleAction(bundle_dir);
}

naim::controller::ControllerActionResult BundleHttpService::Preview(
    const std::string&,
    const std::string&,
    const std::string& bundle_dir,
    const HttpRequest& request) const {
  return bundle_cli_service_.ExecutePreviewBundleAction(bundle_dir,
                                                        FindQueryString(request, "node"));
}

naim::controller::ControllerActionResult BundleHttpService::Plan(
    const std::string& db_path,
    const std::string&,
    const std::string& bundle_dir,
    const HttpRequest&) const {
  return bundle_cli_service_.ExecutePlanBundleAction(db_path, bundle_dir);
}

naim::controller::ControllerActionResult BundleHttpService::PlanHostOps(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const std::string& bundle_dir,
    const HttpRequest& request) const {
  return bundle_cli_service_.ExecutePlanHostOpsAction(
      db_path,
      bundle_dir,
      request_support_.ResolveArtifactsRoot(FindQueryString(request, "artifacts_root"),
                                            default_artifacts_root),
      FindQueryString(request, "node"));
}

naim::controller::ControllerActionResult BundleHttpService::Import(
    const std::string& db_path,
    const std::string&,
    const std::string& bundle_dir,
    const HttpRequest&) const {
  return bundle_cli_service_.ExecuteImportBundleAction(db_path, bundle_dir);
}

naim::controller::ControllerActionResult BundleHttpService::Apply(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const std::string& bundle_dir,
    const HttpRequest& request) const {
  return bundle_cli_service_.ExecuteApplyBundleAction(
      db_path,
      bundle_dir,
      request_support_.ResolveArtifactsRoot(FindQueryString(request, "artifacts_root"),
                                            default_artifacts_root));
}

}  // namespace naim::controller
