#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "http/controller_http_transport.h"
#include "http/controller_http_types.h"
#include "interaction/interaction_http_support.h"
#include "interaction/interaction_response_features.h"
#include "interaction/interaction_types.h"
#include "naim/core/platform_compat.h"

class AuthSupportService;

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

  using PlaneSkillRevoker = std::function<void(const std::string& db_path,
                                               const std::string& skill_id,
                                               int version,
                                               const std::string& reason)>;
  // Revokes a program version that broke its contract in a plane tool call.
  void SetPlaneSkillRevoker(PlaneSkillRevoker revoker) {
    plane_skill_revoker_ = std::move(revoker);
  }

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
};
