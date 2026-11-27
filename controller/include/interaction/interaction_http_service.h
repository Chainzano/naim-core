#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "http/controller_http_transport.h"
#include "http/controller_http_types.h"
#include "interaction/interaction_http_support.h"
#include "interaction/interaction_response_features.h"
#include "interaction/interaction_types.h"
#include "naim/core/platform_compat.h"
#include "naim/state/sqlite_store.h"
#include "skills/plane_tools_service.h"

#include "naim/knowledge/knowledge_types.h"

class AuthSupportService;

namespace naim::controller {

// The Knowledge Vault context request of a chat request: the body with the
// knowledge scope of the owner, the protected scopes that the controller
// admits for it, and the retrieval trace.
struct KnowledgeContextRequest {
  nlohmann::json body = nlohmann::json::object();
  std::vector<std::string> protected_scopes;
  naim::knowledge::KnowledgeRetrievalTrace trace;
};

// Throws std::invalid_argument for an invalid knowledge_scope_id.
KnowledgeContextRequest BuildKnowledgeContextRequest(const PlaneInteractionResolution& resolution,
                                                     const InteractionRequestContext& context);

}  // namespace naim::controller

class InteractionHttpService {
 public:
  explicit InteractionHttpService(InteractionHttpSupport support);

  using StreamEventSender =
      std::function<bool(const std::string&, const nlohmann::json&)>;
  static StreamEventSender MakeDefaultStreamEventSender(
      const naim::controller::PlaneInteractionResolution& resolution,
      StreamEventSender send) {
    const bool streaming = naim::controller::ResponseFeatures(resolution)
                               .at("response_streaming").at("effective").get<bool>();
    return [streaming, send = std::move(send)](
               const std::string& event, const nlohmann::json& payload) {
      if (!streaming && (event == "delta" || event == "reasoning")) {
        return true;
      }
      return send(event, payload);
    };
  }

  naim::controller::PlaneInteractionResolution ResolvePlane(
      const std::string& db_path,
      const std::string& plane_name) const;

  naim::controller::InteractionSessionResult ExecuteSession(
      const naim::controller::PlaneInteractionResolution& resolution,
      const naim::controller::InteractionRequestContext& request_context) const;

  std::optional<naim::controller::InteractionValidationError> ResolveRequestSkills(
      const naim::controller::PlaneInteractionResolution& resolution,
      naim::controller::InteractionRequestContext* request_context) const;

  std::optional<naim::controller::InteractionValidationError> ResolveRequestBrowsing(
      const naim::controller::PlaneInteractionResolution& resolution,
      naim::controller::InteractionRequestContext* request_context) const;

  std::optional<naim::controller::InteractionValidationError> ResolveRequestKnowledge(
      const naim::controller::PlaneInteractionResolution& resolution,
      naim::controller::InteractionRequestContext* request_context) const;

  // Prepares the plane tools of the available program skills and checks the
  // naim_ctx results of the history. The session executors run the rounds.
  std::optional<naim::controller::InteractionValidationError> ResolveRequestPlaneTools(
      const naim::controller::PlaneInteractionResolution& resolution,
      naim::controller::InteractionRequestContext* request_context) const;

  std::optional<naim::controller::InteractionValidationError> ResolveRequestContext(
      const naim::controller::PlaneInteractionResolution& resolution,
      naim::controller::InteractionRequestContext* request_context) const;

  const InteractionHttpSupport& support_for_proxy() const { return support_; }

  // The plane tools backends of this process: the plane skill runner, the
  // Knowledge Vault and WebGateway, the revoker and skill creation.
  naim::controller::PlaneToolsBackends MakePlaneToolsBackends() const;

  using PlaneSkillRevoker = std::function<void(const std::string& db_path,
                                               const std::string& skill_id,
                                               int version,
                                               const std::string& reason)>;
  // Revokes a program version that broke its contract in a plane tool call.
  void SetPlaneSkillRevoker(PlaneSkillRevoker revoker) {
    plane_skill_revoker_ = std::move(revoker);
  }

  using SkillsFactoryRequester =
      std::function<HttpResponse(const std::string& db_path, const HttpRequest& request)>;
  using PlaneSkillAttacher = std::function<void(const std::string& db_path,
                                                const std::string& plane_name,
                                                const std::string& skill_id,
                                                const std::vector<std::string>& effects)>;
  // The SkillsFactory route (through its upstream when configured) and the
  // plane catalog that skill creation by the model uses.
  void SetSkillAuthoring(SkillsFactoryRequester factory, PlaneSkillAttacher attach) {
    skills_factory_requester_ = std::move(factory);
    plane_skill_attacher_ = std::move(attach);
  }

  // Runs the model loop of a background skill creation job through the
  // default protocol executor of the plane: the authoring rules as the
  // system prompt, the task as the user message, and only skill_read and
  // skill_draft. Throws when the job cannot run.
  void RunSkillAuthoringJob(
      const std::string& db_path, const naim::SkillAuthoringJobRecord& job,
      const std::shared_ptr<naim::controller::SkillAuthoring>& authoring) const;
  // The model loop of a job on a resolved plane. Dispatch waits and model
  // reads end when the job stops.
  void RunSkillAuthoringJobOn(
      const naim::controller::PlaneInteractionResolution& resolution,
      const naim::SkillAuthoringJobRecord& job,
      const std::shared_ptr<naim::controller::SkillAuthoring>& authoring) const;

  HttpResponse BuildSessionResponse(
      const naim::controller::PlaneInteractionResolution& resolution,
      const naim::controller::InteractionRequestContext& request_context,
      const naim::controller::InteractionSessionResult& result) const;

  HttpResponse ProxyJson(
      const naim::controller::PlaneInteractionResolution& resolution,
      const std::string& request_id,
      const std::string& method,
      const std::string& path,
      const std::string& body = "") const;


 void StreamPlaneInteractionSse(
      naim::platform::SocketHandle client_fd,
      const std::string& db_path,
      const HttpRequest& request,
      AuthSupportService& auth_support) const;

  // Internal execution step. Authentication and request preparation must
  // finish before this method is called. It is not an HTTP route.
  void StreamPreparedInteractionSse(naim::platform::SocketHandle client_fd,
      const std::string& db_path, const std::string& request_id,
      naim::controller::InteractionStreamSetup setup) const;

 private:
  InteractionHttpSupport support_;
  PlaneSkillRevoker plane_skill_revoker_;
  SkillsFactoryRequester skills_factory_requester_;
  PlaneSkillAttacher plane_skill_attacher_;
};
