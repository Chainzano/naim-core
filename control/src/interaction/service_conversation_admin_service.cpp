#include "naim/control/interaction/service_conversation_admin_service.h"

#include <optional>
#include <stdexcept>

#include "naim/control/interaction/interaction_conversation_archive_service.h"
#include "naim/state/interaction_owner_removal.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

using nlohmann::json;

json ServiceConversationAdminService::Show(
    const naim::ControllerStore& store,
    const std::string& plane_name,
    const std::string& service_account_id) const {
  const auto account = RequireAccount(store, plane_name, service_account_id);
  auto payload = BuildPayload(
      plane_name, account,
      store.CountInteractionDataForOwner(plane_name, OwnerKind(account), std::nullopt));
  payload["service_account_name"] = account.name;
  payload["service_account_revoked"] = !account.revoked_at.empty();
  return payload;
}

json ServiceConversationAdminService::Delete(
    naim::ControllerStore& store,
    const std::string& db_path,
    const std::string& plane_name,
    const std::string& service_account_id,
    int expected_sessions,
    const AuditActor& actor) const {
  const auto account = RequireAccount(store, plane_name, service_account_id);
  const auto removal = store.BeginInteractionOwnerRemoval(
      plane_name, OwnerKind(account), std::nullopt, expected_sessions);
  auto payload = BuildPayload(plane_name, account, removal->counts());
  store.InsertAuthAuditEvent({0, "service_conversations.delete", "success",
                              actor.user_id, "", actor.origin, payload.dump(), ""});
  // Remove the files last. If this fails, the records and the audit log do not
  // change, and the same command can run again.
  payload["archive_files_removed"] =
      InteractionConversationArchiveService{}.RemoveArchiveFiles(
          db_path, plane_name, removal->sessions());
  removal->Commit();
  payload["status"] = "deleted";
  return payload;
}

naim::ServiceAccountRecord ServiceConversationAdminService::RequireAccount(
    const naim::ControllerStore& store,
    const std::string& plane_name,
    const std::string& service_account_id) {
  if (!store.LoadPlane(plane_name).has_value()) {
    throw std::runtime_error("plane '" + plane_name + "' was not found");
  }
  const auto account = store.LoadServiceAccountById(service_account_id);
  if (!account.has_value()) {
    throw std::runtime_error(
        "service account '" + service_account_id + "' was not found");
  }
  return *account;
}

std::string ServiceConversationAdminService::OwnerKind(
    const naim::ServiceAccountRecord& account) {
  return "service_account:" + account.id;
}

json ServiceConversationAdminService::BuildPayload(
    const std::string& plane_name,
    const naim::ServiceAccountRecord& account,
    const naim::InteractionOwnerDataCounts& counts) {
  return json{
      {"plane", plane_name},
      {"service_account_id", account.id},
      {"sessions", counts.sessions},
      {"messages", counts.messages},
      {"summaries", counts.summaries},
      {"archives", counts.archives},
  };
}

}  // namespace naim::controller
