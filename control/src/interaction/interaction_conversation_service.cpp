#include "naim/control/interaction/interaction_conversation_service.h"
#include "naim/control/interaction/provided_context_policy.h"

#include "naim/control/interaction/provided_context_policy.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <stdexcept>
#include <vector>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/interaction/interaction_conversation_archive_service.h"
#include "naim/control/interaction/interaction_conversation_payload_builder.h"
#include "naim/control/interaction/interaction_conversation_record_builder.h"
#include "naim/control/interaction/interaction_request_identity_support.h"
#include "naim/control/skills/plane_skills_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/store_transaction.h"
#include "naim/text/unicode_casefold.h"

namespace naim::controller {

using nlohmann::json;

namespace {

bool ValidConversationKey(const json &key) {
  if (!key.is_string()) return false;
  const auto &text = key.get_ref<const std::string &>();
  return !text.empty() && text.size() <= 128 &&
         std::all_of(text.begin(), text.end(), [](unsigned char ch) {
           return std::isalnum(ch) || ch == '.' || ch == '_' || ch == ':' ||
                  ch == '-';
         });
}

int EffectivePromptTokens(const InteractionSessionResult &result) {
  if (!result.segments.empty()) {
    return result.segments.back().prompt_tokens;
  }
  return result.total_prompt_tokens;
}

} // namespace

InteractionConversationPrincipal BuildInteractionConversationPrincipal(
    const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>
        &authenticated) {
  InteractionConversationPrincipal principal;
  if (!authenticated.has_value()) {
    return principal;
  }

  const auto &[user, session] = *authenticated;
  principal.auth_session_kind = session.session_kind;
  principal.authenticated = true;
  if (session.session_kind == "service") {
    const std::string stable_id =
        session.principal_id.empty()
            ? session.token_hash.substr(0, 24)
            : session.principal_id;
    principal.owner_kind = "service_account:" + stable_id;
    return principal;
  }
  if (session.session_kind == "secured_ssh" ||
      user.role == "secured_connection") {
    // The stored hash equals the earlier SHA-256 of the raw token, so the
    // owner of existing conversations does not change.
    principal.owner_kind = "secured_connection:" + session.token_hash.substr(0, 24);
    return principal;
  }
  principal.owner_kind = "user";
  principal.owner_user_id = user.id;
  return principal;
}

std::optional<InteractionConversationPrincipal> ResolveInteractionSubjectPrincipal(
    naim::ControllerStore& store,
    const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>& authenticated,
    const std::string& plane_name, const std::string& external_subject_id) {
  if (external_subject_id.empty() || external_subject_id.size() > 256 ||
      std::any_of(external_subject_id.begin(), external_subject_id.end(),
                  [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; }) ||
      !authenticated.has_value() || authenticated->second.session_kind != "service") {
    return std::nullopt;
  }
  const auto& service_id = authenticated->second.principal_id;
  const auto account = store.LoadServiceAccountById(service_id);
  if (!account.has_value() ||
      (!account->plane_name.empty() && account->plane_name != plane_name)) {
    return std::nullopt;
  }
  const auto scopes = json::parse(account->scopes_json, nullptr, false);
  if (!scopes.is_array() ||
      std::find(scopes.begin(), scopes.end(), "subject:access") == scopes.end()) {
    return std::nullopt;
  }
  const auto subject_hash = naim::ComputeSha256Hex(
      plane_name + ":" + service_id + ":" + external_subject_id);
  store.UpsertInteractionSubjectBinding(plane_name, service_id, subject_hash);
  InteractionConversationPrincipal principal;
  principal.owner_kind = "external_subject:" + service_id + ":" + subject_hash;
  principal.auth_session_kind = "service";
  principal.authenticated = true;
  return principal;
}

std::optional<InteractionConversationPrincipal> ResolveInteractionRequestPrincipal(
    naim::ControllerStore& store,
    const std::optional<std::pair<naim::UserRecord, naim::AuthSessionRecord>>& authenticated,
    const std::string& plane_name, const std::string& external_subject_id) {
  if (external_subject_id.empty()) {
    if (authenticated.has_value() && authenticated->second.session_kind == "service") {
      const auto account = store.LoadServiceAccountById(authenticated->second.principal_id);
      const auto scopes = account.has_value()
          ? json::parse(account->scopes_json, nullptr, false) : json::array();
      if (scopes.is_array() &&
          std::find(scopes.begin(), scopes.end(), "subject:access") != scopes.end()) {
        return std::nullopt;
      }
    }
    return BuildInteractionConversationPrincipal(authenticated);
  }
  return ResolveInteractionSubjectPrincipal(
      store, authenticated, plane_name, external_subject_id);
}

std::optional<InteractionValidationError>
InteractionConversationService::PrepareRequest(
    const std::string &db_path, const PlaneInteractionResolution &resolution,
    const InteractionConversationPrincipal &principal,
    InteractionRequestContext *context) const {
  const InteractionConversationArchiveService archive_service;
  const InteractionConversationPayloadBuilder payload_builder;
  const InteractionRequestIdentitySupport request_identity_support;
  if (context == nullptr) {
    throw std::invalid_argument("interaction request context is required");
  }

  // The client names the conversation of a request that keeps no history;
  // only this conversation gets the notices of its background skill jobs.
  if (context->payload.contains("conversation_key")) {
    if (!ValidConversationKey(context->payload.at("conversation_key"))) {
      return InteractionValidationError{
          "conversation_key_invalid",
          "conversation_key is a string of 1 to 128 characters: A-Z, a-z, 0-9, "
          "'.', '_', ':' and '-'",
          false, json::object()};
    }
    context->conversation_key =
        context->payload.at("conversation_key").get<std::string>();
    context->payload.erase("conversation_key");
  }

  if (ProvidedContextPolicy{}.IsProvidedOnly(context->payload)) {
    try {
      ProvidedContextPolicy{}.Validate(context->payload);
    } catch (const std::invalid_argument &error) {
      return InteractionValidationError{"invalid_context_mode", error.what(),
                                        false, json::object()};
    }
    if (context->requested_session_id.has_value())
      return InteractionValidationError{
          "store_session_conflict",
          "provided context cannot continue a saved session", false,
          json::object()};
    context->persist_conversation = false;
    context->owner_kind = principal.owner_kind;
    context->owner_user_id = principal.owner_user_id;
    context->auth_session_kind = principal.auth_session_kind;
    context->delta_messages = context->client_messages;
    context->conversation_session_id.clear();
    context->session_context_state = json::object();
    return std::nullopt;
  }

  if (context->payload.contains("store") &&
      !context->payload.at("store").is_boolean()) {
    return InteractionValidationError{
        "store_invalid", "store must be a boolean", false, json::object()};
  }
  context->persist_conversation = context->payload.value("store", true);
  // Consume the controller policy before building runtime requests.
  context->payload.erase("store");
  if (!context->persist_conversation &&
      context->requested_session_id.has_value()) {
    return InteractionValidationError{
        "store_session_conflict", "store=false cannot continue a saved session",
        false, json::object()};
  }

  context->owner_kind = principal.owner_kind;
  context->owner_user_id = principal.owner_user_id;
  context->auth_session_kind = principal.auth_session_kind;
  context->delta_messages = context->client_messages;

  if (!context->persist_conversation) {
    // Keep runtime correlation, but do not read or write conversation history.
    context->conversation_session_id =
        request_identity_support.GenerateSessionId();
    context->expected_session_version = 0;
    context->session_context_state = json::object();
    context->payload["session_id"] = context->conversation_session_id;
    context->payload[kInteractionSessionContextStatePayloadKey] =
        context->session_context_state;
    context->payload["messages"] = context->client_messages;
    return std::nullopt;
  }

  archive_service.MaybeArchiveInactiveSessions(db_path);
  const std::string plane_name =
      resolution.status_payload.value("plane_name", std::string{});
  naim::ControllerStore store(db_path);
  store.Initialize();

  std::optional<naim::InteractionSessionRecord> session;
  std::vector<naim::InteractionMessageRecord> stored_records;
  std::vector<naim::InteractionSummaryRecord> summary_records;
  std::vector<json> stored_messages;

  if (context->requested_session_id.has_value()) {
    session = store.LoadInteractionSessionForOwner(
        plane_name, *context->requested_session_id, principal.owner_kind,
        principal.owner_user_id);
    if (!session.has_value()) {
      const auto owner_any_plane = store.LoadInteractionSessionForOwnerAnyPlane(
          *context->requested_session_id, principal.owner_kind,
          principal.owner_user_id);
      if (owner_any_plane.has_value() &&
          owner_any_plane->plane_name != plane_name) {
        return InteractionValidationError{
            "session_plane_mismatch",
            "conversation session belongs to a different plane",
            false,
            json::object(),
        };
      }
      if (const auto restore_error = archive_service.RestoreArchivedSession(
              store, plane_name, *context->requested_session_id,
              principal.owner_kind, principal.owner_user_id);
          !restore_error.has_value() ||
          restore_error->code != "session_not_found") {
        if (restore_error.has_value()) {
          return restore_error;
        }
        context->session_restored_from_archive = true;
        session = store.LoadInteractionSessionForOwner(
            plane_name, *context->requested_session_id, principal.owner_kind,
            principal.owner_user_id);
      }
    } else if (session->state == "archived") {
      if (const auto restore_error = archive_service.RestoreArchivedSession(
              store, plane_name, session->session_id, principal.owner_kind,
              principal.owner_user_id);
          restore_error.has_value()) {
        return restore_error;
      }
      context->session_restored_from_archive = true;
      session = store.LoadInteractionSessionForOwner(
          plane_name, session->session_id, principal.owner_kind,
          principal.owner_user_id);
    }

    if (!session.has_value()) {
      return InteractionValidationError{
          "session_not_found",
          "conversation session was not found",
          false,
          json::object(),
      };
    }

    stored_records = store.LoadInteractionMessages(session->session_id);
    summary_records = store.LoadInteractionSummaries(session->session_id);
    stored_messages = payload_builder.MessageRecordsToJson(stored_records);
    context->expected_session_version = session->version;
    context->conversation_session_id = session->session_id;
    context->session_context_state =
        payload_builder.ParseJsonObject(session->context_state_json);

    const std::size_t prefix = payload_builder.CommonPrefixLength(
        stored_messages, context->client_messages);
    if (prefix > 0 && context->client_messages.is_array()) {
      json delta = json::array();
      for (std::size_t index = prefix; index < context->client_messages.size();
           ++index) {
        delta.push_back(context->client_messages[index]);
      }
      context->delta_messages = std::move(delta);
    }
    if (!context->delta_messages.is_array() ||
        context->delta_messages.empty()) {
      return InteractionValidationError{
          "session_delta_invalid",
          "continuation request must include at least one new message",
          false,
          json::object(),
      };
    }
  } else {
    context->conversation_session_id =
        request_identity_support.GenerateSessionId();
    context->expected_session_version = 0;
    context->session_context_state = json::object();
  }

  context->payload["session_id"] = context->conversation_session_id;
  context->payload[kInteractionSessionContextStatePayloadKey] =
      context->session_context_state;
  context->payload["messages"] = payload_builder.BuildPromptMessages(
      summary_records, stored_messages, context->delta_messages);
  return std::nullopt;
}

std::optional<InteractionValidationError>
InteractionConversationService::PersistResponse(
    const std::string &db_path, const PlaneInteractionResolution &resolution,
    InteractionRequestContext *context,
    const InteractionSessionResult &result) const {
  const InteractionConversationArchiveService archive_service;
  const InteractionConversationPayloadBuilder payload_builder;
  const InteractionConversationRecordBuilder record_builder;
  // A response without a model call can still return calls to the client:
  // the plane resumed a skill call that needs the client again.
  if (context == nullptr || !context->persist_conversation ||
      context->conversation_session_id.empty() ||
      (result.segments.empty() && result.continuation_messages.empty())) {
    return std::nullopt;
  }

  const std::string plane_name =
      resolution.status_payload.value("plane_name", std::string{});
  const std::string now = ControllerTimeSupport::UtcNowSqlTimestamp();

  naim::ControllerStore store(db_path);
  store.Initialize();

  auto session = store.LoadInteractionSessionForOwner(
      plane_name, context->conversation_session_id, context->owner_kind,
      context->owner_user_id);

  std::vector<naim::InteractionMessageRecord> message_records =
      session.has_value() ? store.LoadInteractionMessages(session->session_id)
                          : std::vector<naim::InteractionMessageRecord>{};

  const json usage{
      {"prompt_tokens", result.total_prompt_tokens},
      {"completion_tokens", result.total_completion_tokens},
      {"total_tokens", result.total_tokens},
  };
  const json final_message =
      result.assistant_message.is_object() && !result.assistant_message.empty()
          ? result.assistant_message
          : json{{"role", "assistant"}, {"content", result.content}};
  if (result.continuation_messages.empty()) {
    message_records = record_builder.AppendNewMessageRecords(
        std::move(message_records), context->delta_messages, final_message, usage, now);
  } else {
    // An unfinished response stores what the client sends back: the hidden
    // rounds and the assistant message of the calls that the client answers.
    json messages = context->delta_messages.is_array() ? context->delta_messages
                                                        : json::array();
    for (const auto &message : result.continuation_messages) {
      messages.push_back(message);
    }
    message_records = record_builder.AppendMessageRecords(
        std::move(message_records), messages, usage, now);
  }
  message_records = record_builder.AssignSessionId(
      std::move(message_records), context->conversation_session_id);

  std::vector<json> all_messages =
      payload_builder.MessageRecordsToJson(message_records);
  json context_state =
      context->payload.contains(kInteractionSessionContextStatePayloadKey) &&
              context->payload.at(kInteractionSessionContextStatePayloadKey)
                  .is_object()
          ? context->payload.at(kInteractionSessionContextStatePayloadKey)
          : context->session_context_state;
  context_state["context_compression"] = json{
      {"enabled", result.context_compression_enabled},
      {"status", result.context_compression_status},
      {"dialog_estimate_before", result.dialog_estimate_before},
      {"dialog_estimate_after", result.dialog_estimate_after},
      {"compression_ratio", result.context_compression_ratio},
      {"compressor_id", "context-compression-v1"},
      {"policy_version", "v1"},
  };
  json applied_skill_ids = json::array();
  if (context->payload.contains(PlaneSkillsService::kAppliedSkillsPayloadKey) &&
      context->payload.at(PlaneSkillsService::kAppliedSkillsPayloadKey)
          .is_array()) {
    for (const auto &item :
         context->payload.at(PlaneSkillsService::kAppliedSkillsPayloadKey)) {
      if (item.is_object() && item.contains("id") &&
          item.at("id").is_string()) {
        applied_skill_ids.push_back(item.at("id").get<std::string>());
      }
    }
  }
  context_state["applied_skill_ids"] = applied_skill_ids;

  const auto summary_records = payload_builder.BuildSummaryRecords(
      context->conversation_session_id, all_messages, context_state, now,
      std::max(1, resolution.desired_state.inference.max_model_len),
      context->payload.value("messages", json::array()));

  naim::InteractionSessionRecord updated;
  updated.session_id = context->conversation_session_id;
  updated.plane_name = plane_name;
  updated.owner_kind = context->owner_kind;
  updated.owner_user_id = context->owner_user_id;
  updated.auth_session_kind = context->auth_session_kind;
  updated.state = "active";
  updated.last_used_at = now;
  updated.archive_path = session.has_value() ? session->archive_path : "";
  updated.archive_codec = session.has_value() ? session->archive_codec : "";
  updated.archive_sha256 = session.has_value() ? session->archive_sha256 : "";
  updated.context_state_json = payload_builder.JsonString(context_state);
  updated.latest_prompt_tokens = EffectivePromptTokens(result);
  updated.estimated_context_tokens = payload_builder.EstimateTokensForJson(
      context->payload.value("messages", json::array()));
  const json compression =
      context_state.value("context_compression", json::object());
  if (compression.is_object()) {
    updated.compression_state = compression.value(
        "status", summary_records.empty() ? std::string("none")
                                          : std::string("compressed"));
  } else {
    updated.compression_state = summary_records.empty() ? "none" : "compressed";
  }
  updated.version = session.has_value() ? session->version + 1 : 1;
  updated.created_at = session.has_value() ? session->created_at : now;
  updated.updated_at = now;

  const auto transaction = store.BeginTransaction();
  if (session.has_value()) {
    updated.archived_at.clear();
    if (session->state == "archived" ||
        !store.UpdateInteractionSessionVersioned(updated, session->version)) {
      return InteractionValidationError{
          "session_conflict",
          "conversation session was modified concurrently",
          true,
          json::object(),
      };
    }
  } else {
    store.UpsertInteractionSession(updated);
  }

  store.ReplaceInteractionMessages(updated.session_id, message_records);
  store.ReplaceInteractionSummaries(updated.session_id, summary_records);
  transaction->Commit();
  archive_service.MaybeArchiveInactiveSessions(db_path);
  return std::nullopt;
}

nlohmann::json InteractionConversationService::BuildSessionsListPayload(
    const std::string &db_path, const std::string &plane_name,
    const InteractionConversationPrincipal &principal) const {
  const InteractionConversationPayloadBuilder payload_builder;
  naim::ControllerStore store(db_path);
  store.Initialize();
  json sessions = json::array();
  for (const auto &session :
       store.LoadInteractionSessionsForOwner(
           plane_name, principal.owner_kind, principal.owner_user_id)) {
    const auto messages = store.LoadInteractionMessages(session.session_id);
    const auto summaries = store.LoadInteractionSummaries(session.session_id);
    sessions.push_back(payload_builder.BuildSessionSummaryPayload(
        session, messages.size(), summaries.size()));
  }
  return json{
      {"plane_name", plane_name},
      {"sessions", sessions},
  };
}

nlohmann::json InteractionConversationService::SearchMessagesPayload(
    const std::string &db_path, const std::string &plane_name,
    const InteractionConversationPrincipal &principal, const std::string &query,
    int limit) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  json matches = json::array();
  for (const auto &message : store.SearchInteractionMessagesForOwner(
           plane_name, principal.owner_kind, principal.owner_user_id, query, limit)) {
    matches.push_back({{"session_id", message.session_id},
                       {"seq", message.seq},
                       {"role", message.role},
                       {"content", json::parse(message.content_json, nullptr, false)},
                       {"created_at", message.created_at}});
  }
  const auto folded_query = naim::CaseFoldUtf8(query);
  const InteractionConversationArchiveService archive_service;
  json warnings = json::array();
  for (const auto &session : store.LoadInteractionSessionsForOwner(
           plane_name, principal.owner_kind, principal.owner_user_id)) {
    if (matches.size() >= static_cast<std::size_t>(std::clamp(limit, 1, 50))) break;
    if (session.state != "archived") continue;
    std::optional<json> archived;
    try {
      archived = archive_service.ReadArchivedMessages(
          store, plane_name, session.session_id, principal.owner_kind,
          principal.owner_user_id);
    } catch (const std::exception &) {
      warnings.push_back({{"session_id", session.session_id},
                          {"code", "archive_unavailable"}});
      continue;
    }
    if (!archived.has_value()) continue;
    for (std::size_t index = archived->size(); index > 0; --index) {
      const auto &message = archived->at(index - 1);
      if (!message.is_object() || !message.contains("content")) continue;
      std::string content = message.at("content").is_string()
          ? message.at("content").get<std::string>()
          : message.at("content").dump();
      if (naim::CaseFoldUtf8(content).find(folded_query) == std::string::npos) continue;
      matches.push_back({{"session_id", session.session_id},
                         {"seq", static_cast<int>(index - 1)},
                         {"role", message.value("role", std::string{})},
                         {"content", message.at("content")},
                         {"created_at", session.archived_at},
                         {"archived", true}});
      if (matches.size() >= static_cast<std::size_t>(std::clamp(limit, 1, 50))) break;
    }
  }
  return {{"plane_name", plane_name}, {"matches", matches},
          {"warnings", warnings}};
}

std::optional<nlohmann::json>
InteractionConversationService::BuildSessionDetailPayload(
    const std::string &db_path, const std::string &plane_name,
    const InteractionConversationPrincipal &principal,
    const std::string &session_id) const {
  const InteractionConversationPayloadBuilder payload_builder;
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto session = store.LoadInteractionSessionForOwner(
      plane_name, session_id, principal.owner_kind, principal.owner_user_id);
  if (!session.has_value()) {
    return std::nullopt;
  }

  const auto messages = store.LoadInteractionMessages(session_id);
  const auto summaries = store.LoadInteractionSummaries(session_id);

  return json{
      {"session", payload_builder.BuildSessionSummaryPayload(
                      *session, messages.size(), summaries.size())},
      {"messages", payload_builder.BuildSessionMessagesPayload(messages)},
      {"summaries", payload_builder.BuildSessionSummariesPayload(summaries)},
  };
}

bool InteractionConversationService::DeleteSession(
    const std::string &db_path, const std::string &plane_name,
    const InteractionConversationPrincipal &principal,
    const std::string &session_id) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto session = store.LoadInteractionSessionForOwner(
      plane_name, session_id, principal.owner_kind, principal.owner_user_id);
  const auto archive = store.LoadInteractionArchiveForOwner(
      plane_name, session_id, principal.owner_kind, principal.owner_user_id);
  if (!store.DeleteInteractionSessionForOwner(plane_name, session_id,
                                              principal.owner_kind,
                                              principal.owner_user_id)) {
    return false;
  }
  const std::string archive_path =
      archive.has_value() ? archive->archive_path
                          : (session.has_value() ? session->archive_path : "");
  if (!archive_path.empty()) {
    std::error_code error;
    std::filesystem::remove(std::filesystem::path(archive_path), error);
  }
  return true;
}

} // namespace naim::controller
