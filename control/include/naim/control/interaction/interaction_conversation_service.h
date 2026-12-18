#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/interaction/interaction_service.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

struct InteractionConversationPrincipal {
  std::string owner_kind = "anonymous";
  std::optional<int> owner_user_id;
  std::string auth_session_kind;
  bool authenticated = false;
};

InteractionConversationPrincipal BuildInteractionConversationPrincipal(
    const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
        &authenticated);

std::optional<InteractionConversationPrincipal> ResolveInteractionSubjectPrincipal(
    naim::ControllerStore& store,
    const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>& authenticated,
    const std::string& plane_name, const std::string& external_subject_id);

std::optional<InteractionConversationPrincipal> ResolveInteractionRequestPrincipal(
    naim::ControllerStore& store,
    const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>& authenticated,
    const std::string& plane_name, const std::string& external_subject_id);

class InteractionConversationService final {
public:
  std::optional<InteractionValidationError>
  PrepareRequest(const std::string &db_path,
                 const PlaneInteractionResolution &resolution,
                 const InteractionConversationPrincipal &principal,
                 InteractionRequestContext *context) const;

  std::optional<InteractionValidationError>
  PersistResponse(const std::string &db_path,
                  const PlaneInteractionResolution &resolution,
                  InteractionRequestContext *context,
                  const InteractionSessionResult &result) const;

  nlohmann::json BuildSessionsListPayload(const std::string &db_path,
                                          const std::string &plane_name,
                                          const InteractionConversationPrincipal &principal) const;

  nlohmann::json SearchMessagesPayload(const std::string &db_path,
                                       const std::string &plane_name,
                                       const InteractionConversationPrincipal &principal,
                                       const std::string &query, int limit) const;

  std::optional<nlohmann::json>
  BuildSessionDetailPayload(const std::string &db_path,
                            const std::string &plane_name,
                            const InteractionConversationPrincipal &principal,
                            const std::string &session_id) const;

  bool DeleteSession(const std::string &db_path, const std::string &plane_name,
                     const InteractionConversationPrincipal &principal,
                     const std::string &session_id) const;
};

} // namespace naim::controller
