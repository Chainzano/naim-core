#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "naim/api/http/routed_request.h"
#include "naim/control/knowledge/knowledge_vault_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/models.h"

namespace naim::controller {

class KnowledgeVaultHttpService final {
 public:
  explicit KnowledgeVaultHttpService(KnowledgeVaultService service = {});
  static bool IsReadOnlyRequest(const RoutedRequest& request);
  // The requests of a session of a user who is not an administrator: reads, and
  // on the path of a plane also the client sync. All other requests are closed.
  static bool IsOpenForUser(const RoutedRequest& request);
  // The path in the Knowledge Vault service: the part after /knowledge-vault.
  // The request must have a route of the Knowledge Vault.
  static std::string ServicePath(const RoutedRequest& request);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const RoutedRequest& request) const;
  // Handles the data routes and the status route of the vault of the plane.
  // Control and maintenance of a vault are not open on the path of a plane.
  std::optional<HttpResponse> HandlePlaneRequest(
      const std::string& db_path,
      const RoutedRequest& request,
      const naim::DesiredState& desired_state,
      const std::string& plane_name) const;
  // The private data of owners (subject memory, skill data) is not open
  // through the generic Knowledge Vault routes for a caller that is not an
  // administrator: `owner_scope` is removed, and a protected scope in
  // `scope_ids` / `scope_id` or a subject memory or skill data id (path or
  // body) is refused. Returns the refusal, else changes `request` in place.
  static std::optional<HttpResponse> GuardProtectedKnowledge(const std::string& service_path,
                                                             HttpRequest* request);
  // Limits the client sync and the record writes on the path of a plane to the
  // records of the plane. For a caller that is not an administrator. `request`
  // is the request of `routed` after GuardProtectedKnowledge.
  static void LimitToPlane(const RoutedRequest& routed, HttpRequest* request);
  // `POST blocks`, `blocks/purge-batch` and `PUT heads` can change the records
  // of other planes, but not a stored record with a private owner. For a caller
  // that is not an administrator.
  static void ClosePrivateRecords(std::string_view service_path, HttpRequest* request);
  // The vault of the plane. The caller cannot select it.
  static std::string PlaneServiceId(const naim::DesiredState& desired_state);
  static HttpRequest BuildPlaneScopedRequest(
      const RoutedRequest& request,
      const naim::DesiredState& desired_state,
      const std::string& plane_name);

 private:
  enum class Action { kStatus, kCandidates, kElect, kApply, kAttach, kStop };

  HttpResponse Control(Action action, const std::string& db_path,
                       const HttpRequest& request) const;
  // Sets a limit that the runtime applies. The caller cannot change it.
  static void SetLimit(HttpRequest* request, const char* limit);
  static bool IsPlaneRequest(const RoutedRequest& request);
  // `path` is the path in the Knowledge Vault service, here and below.
  static bool IsClientSync(std::string_view path);
  // A write that the runtime can limit to one plane. `POST blocks` and
  // `purge-batch` are not in it: planes that share a vault replace and purge the
  // blocks of each other.
  static bool IsRecordWrite(const std::string& method, std::string_view path);
  // The runtime drops empty path segments, the access checks do not. A request
  // path that is not in its exact form is refused, so both read the same path.
  static bool HasExactForm(std::string_view path);
  static bool IsOpenForPlane(const std::string& method, std::string_view path);
  static HttpResponse RouteNotFound();
  static nlohmann::json ParseJsonBody(const HttpRequest& request);
  static KnowledgeVaultCandidatesQuery CandidatesQuery(const HttpRequest& request);

  KnowledgeVaultService service_;
};

}  // namespace naim::controller
