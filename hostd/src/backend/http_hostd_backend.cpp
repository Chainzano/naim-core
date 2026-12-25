#include "naim/host/backend/http_hostd_backend.h"
#include "naim/host/app/hostd_lora_profile.h"
#include "naim/host/app/hostd_training_group_support.h"
#include "naim/security/host_session_protocol.h"

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <stdexcept>
#include <thread>

#include "naim/core/host_protocol_limits.h"
#include "naim/core/platform_compat.h"
#include "naim/security/crypto_utils.h"

namespace naim::hostd {

namespace {

std::string JsonNullableStringOrEmpty(const nlohmann::json &payload,
                                      const char *key) {
  const auto it = payload.find(key);
  if (it == payload.end() || it->is_null() || !it->is_string()) {
    return {};
  }
  return it->get<std::string>();
}

// The address of this host on the network of the hosts: the plane links of
// the other hosts connect to it (see naim::PlaneLinkSpec). It is
// NAIM_HOSTD_LINK_ADDRESS, or the local address of the route to the
// controller. A loopback address is not a link address.
std::string HostLinkAddress(const std::string &controller_url) {
  if (const char *value = std::getenv("NAIM_HOSTD_LINK_ADDRESS");
      value != nullptr && *value != '\0') {
    return value;
  }
  const std::size_t scheme = controller_url.find("://");
  std::string authority =
      controller_url.substr(scheme == std::string::npos ? 0 : scheme + 3);
  authority = authority.substr(0, authority.find('/'));
  std::string host = authority;
  std::string port = "80";
  if (!authority.empty() && authority.front() == '[') {
    const std::size_t end = authority.find(']');
    if (end == std::string::npos) return {};
    host = authority.substr(1, end - 1);
    if (end + 1 < authority.size() && authority[end + 1] == ':')
      port = authority.substr(end + 2);
  } else if (const std::size_t colon = authority.rfind(':');
             colon != std::string::npos) {
    host = authority.substr(0, colon);
    port = authority.substr(colon + 1);
  }
  naim::platform::EnsureSocketsInitialized();
  addrinfo hints{};
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo *result = nullptr;
  if (host.empty() ||
      getaddrinfo(host.c_str(), port.c_str(), &hints, &result) != 0) {
    return {};
  }
  std::string address;
  // A UDP connect only selects the route; it sends no packet.
#if defined(_WIN32)
  const auto fd = WSASocketW(result->ai_family, SOCK_DGRAM, 0, nullptr, 0,
                            WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#elif defined(SOCK_CLOEXEC)
  const auto fd = socket(result->ai_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
#else
  const auto fd = socket(result->ai_family, SOCK_DGRAM, 0);
#endif
  sockaddr_storage local{};
  socklen_t local_size = sizeof(local);
  if (naim::platform::IsSocketValid(fd) &&
      connect(fd, result->ai_addr, static_cast<socklen_t>(result->ai_addrlen)) == 0 &&
      getsockname(fd, reinterpret_cast<sockaddr *>(&local), &local_size) == 0) {
    char text[INET6_ADDRSTRLEN] = {};
    const void *raw =
        local.ss_family == AF_INET
            ? static_cast<const void *>(
                  &reinterpret_cast<const sockaddr_in *>(&local)->sin_addr)
            : static_cast<const void *>(
                  &reinterpret_cast<const sockaddr_in6 *>(&local)->sin6_addr);
    if (inet_ntop(local.ss_family, raw, text, sizeof(text)) != nullptr) {
      address = text;
    }
  }
  if (naim::platform::IsSocketValid(fd)) {
    naim::platform::CloseSocket(fd);
  }
  freeaddrinfo(result);
  if (address.starts_with("127.") || address == "::1") return {};
  return address;
}

nlohmann::json HeartbeatPayload(const std::string &controller_url,
                                const std::string &node_name,
                                const std::string &status_message) {
  nlohmann::json payload{{"node_name", node_name},
                         {"session_state", "connected"},
                         {"status_message", status_message}};
  if (const auto address = HostLinkAddress(controller_url); !address.empty()) {
    payload["link_address"] = address;
  }
  return payload;
}

} // namespace

HttpHostdBackend::HttpHostdBackend(
    std::string controller_url, std::string private_key_base64,
    std::string trusted_controller_fingerprint, std::string onboarding_key,
    std::string onboarding_key_file, std::string node_name,
    std::string storage_root, const IHttpHostdBackendSupport &support)
    : controller_url_(std::move(controller_url)),
      private_key_base64_(std::move(private_key_base64)),
      trusted_controller_fingerprint_(
          std::move(trusted_controller_fingerprint)),
      onboarding_key_(std::move(onboarding_key)),
      onboarding_key_file_(std::move(onboarding_key_file)),
      configured_node_name_(std::move(node_name)),
      storage_root_(std::move(storage_root)), support_(support),
      client_id_(
          naim::ComputeSha256Hex(naim::RandomTokenBase64(24)).substr(0, 32)) {}

std::unique_ptr<HostdBackend> HttpHostdBackend::NewPublicationSession() const {
  return std::make_unique<HttpHostdBackend>(
      controller_url_, private_key_base64_, trusted_controller_fingerprint_,
      onboarding_key_, onboarding_key_file_, configured_node_name_,
      storage_root_, support_);
}

std::optional<naim::HostAssignment>
HttpHostdBackend::ClaimNextHostAssignment(const std::string &node_name,
                                          bool control_only,
                                          bool workspace_release_allowed,
                                          bool download_allowed) {
  EnsureSession(node_name, "claiming next assignment");
  const auto payload = SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/assignments/next",
      nlohmann::json{
          {"node_name", node_name},
          {"preferred_control_transport", "http-long-poll"},
          {"control_only", control_only},
          {"workspace_release_allowed", workspace_release_allowed},
          {"download_allowed", download_allowed},
          {"wait_ms",
           control_only
               ? 1000
               : naim::host_protocol_limits::kAssignmentLongPollMaximumMs},
      },
      "assignments/next");
  if (!payload.contains("assignment") || payload["assignment"].is_null()) {
    return std::nullopt;
  }
  return support_.ParseAssignmentPayload(payload["assignment"]);
}

std::optional<naim::HostAssignment>
HttpHostdBackend::ClaimRuntimeRequest(const std::string &node_name,
                                      const std::string &busy_plane) {
  EnsureSession(node_name, "claiming a runtime request");
  const auto payload = SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/assignments/next",
      nlohmann::json{
          {"node_name", node_name},
          {"preferred_control_transport", "http-long-poll"},
          {"control_only", true},
          {"workspace_release_allowed", false},
          {"busy_plane", busy_plane},
          {"wait_ms", 1000},
      },
      "assignments/next");
  if (!payload.contains("assignment") || payload["assignment"].is_null()) {
    return std::nullopt;
  }
  return support_.ParseAssignmentPayload(payload["assignment"]);
}

bool HttpHostdBackend::TransitionClaimedHostAssignment(
    const int assignment_id, const naim::HostAssignmentStatus status,
    const std::string &status_message) {
  EnsureSession(configured_node_name_, "transitioning assignment status");
  if (status == naim::HostAssignmentStatus::Applied) {
    SendEncryptedControllerJsonRequest(
        "/api/v1/hostd/assignments/" + std::to_string(assignment_id) +
            "/applied",
        nlohmann::json{{"status_message", status_message}},
        "assignments/" + std::to_string(assignment_id) + "/applied");
    return true;
  }
  if (status == naim::HostAssignmentStatus::Pending ||
      status == naim::HostAssignmentStatus::Failed) {
    SendEncryptedControllerJsonRequest(
        "/api/v1/hostd/assignments/" + std::to_string(assignment_id) +
            "/failed",
        nlohmann::json{
            {"status_message", status_message},
            {"retry", status == naim::HostAssignmentStatus::Pending},
        },
        "assignments/" + std::to_string(assignment_id) + "/failed");
    return true;
  }
  throw std::runtime_error("unsupported remote assignment transition");
}

bool HttpHostdBackend::UpdateHostAssignmentProgress(
    const int assignment_id, const nlohmann::json &progress) {
  EnsureSession(configured_node_name_, "updating assignment progress");
  const auto result = SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/assignments/" + std::to_string(assignment_id) +
          "/progress",
      progress, "assignments/" + std::to_string(assignment_id) + "/progress");
  return result.value("updated", false);
}

bool HttpHostdBackend::MayContinueTrainingPublication(
    int assignment_id, bool saving_completed_work) {
  EnsureSession(configured_node_name_, "checking training publication control");
  const auto result = SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/assignments/" + std::to_string(assignment_id) +
          "/progress",
      nlohmann::json{{"control_poll", true},
                     {"saving_completed_work", saving_completed_work}},
      "assignments/" + std::to_string(assignment_id) + "/progress");
  return result.value("continue", false);
}

bool HttpHostdBackend::MayContinueModelDownload(int assignment_id) {
  EnsureSession(configured_node_name_, "checking model download control");
  const auto result = SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/assignments/" + std::to_string(assignment_id) +
          "/progress",
      nlohmann::json{{"control_poll", true}},
      "assignments/" + std::to_string(assignment_id) + "/progress");
  return result.value("continue", false);
}

bool HttpHostdBackend::IsTrainingAssignmentClosed(int assignment_id) {
  EnsureSession(configured_node_name_, "checking training closure");
  const auto result = SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/assignments/" + std::to_string(assignment_id) +
          "/progress",
      nlohmann::json{{"control_poll", true}, {"saving_completed_work", true}},
      "assignments/" + std::to_string(assignment_id) + "/progress");
  return result.value("closed", false);
}

nlohmann::json HttpHostdBackend::RequestModelArtifactChunk(
    const std::string &requester_node_name, const std::string &source_node_name,
    const std::string &source_path, const std::uintmax_t offset,
    const std::uintmax_t max_bytes, int assignment_id) {
  EnsureSession(requester_node_name, "requesting model artifact chunk");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/model-artifacts/chunks/request",
      nlohmann::json{
          {"requester_node_name", requester_node_name},
          {"requester_assignment_id", assignment_id},
          {"source_node_name", source_node_name},
          {"source_path", source_path},
          {"offset", offset},
          {"max_bytes", max_bytes},
      },
      "model-artifacts/chunks/request");
}

nlohmann::json
HttpHostdBackend::LoadModelArtifactChunk(const std::string &requester_node_name,
                                         const int assignment_id) {
  EnsureSession(requester_node_name, "loading model artifact chunk");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/model-artifacts/chunks/poll",
      nlohmann::json{
          {"requester_node_name", requester_node_name},
          {"assignment_id", assignment_id},
      },
      "model-artifacts/chunks/poll");
}

nlohmann::json HttpHostdBackend::RequestModelArtifactManifest(
    const std::string &requester_node_name, const std::string &source_node_name,
    const std::vector<std::string> &source_paths, int assignment_id) {
  EnsureSession(requester_node_name, "requesting model artifact manifest");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/model-artifacts/manifest/request",
      nlohmann::json{
          {"requester_node_name", requester_node_name},
          {"requester_assignment_id", assignment_id},
          {"source_node_name", source_node_name},
          {"source_paths", source_paths},
      },
      "model-artifacts/manifest/request");
}

nlohmann::json HttpHostdBackend::LoadModelArtifactManifest(
    const std::string &requester_node_name, const int assignment_id) {
  EnsureSession(requester_node_name, "loading model artifact manifest");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/model-artifacts/manifest/poll",
      nlohmann::json{
          {"requester_node_name", requester_node_name},
          {"assignment_id", assignment_id},
      },
      "model-artifacts/manifest/poll");
}

nlohmann::json HttpHostdBackend::RequestFileTransferTicket(
    const std::string &requester_node_name, const std::string &source_node_name,
    const std::vector<std::string> &source_paths, int assignment_id) {
  EnsureSession(requester_node_name, "requesting LAN file transfer ticket");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/file-transfer-tickets",
      nlohmann::json{
          {"requester_node_name", requester_node_name},
          {"requester_assignment_id", assignment_id},
          {"source_node_name", source_node_name},
          {"source_paths", source_paths},
      },
      "file-transfer-tickets/create");
}

nlohmann::json HttpHostdBackend::RequestImageTransferTicket(
    const std::string &requester_node_name, const std::string &source_node_name,
    const std::string &image) {
  EnsureSession(requester_node_name, "requesting LAN image transfer ticket");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/image-transfer-tickets",
      nlohmann::json{
          {"source_node_name", source_node_name},
          {"image", image},
      },
      "image-transfer-tickets/create");
}

nlohmann::json HttpHostdBackend::ValidateFileTransferTicket(
    const std::string &source_node_name, const std::string &ticket_id) {
  EnsureSession(source_node_name, "validating LAN file transfer ticket");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/file-transfer-tickets/validate",
      nlohmann::json{{"ticket_id", ticket_id}},
      "file-transfer-tickets/validate");
}

nlohmann::json HttpHostdBackend::RequestFileUploadTicket(
    const std::string &uploader_node_name, const std::string &target_node_name,
    const std::string &target_relative_path, const std::string &sha256,
    std::uintmax_t size_bytes, bool if_missing, int assignment_id) {
  EnsureSession(uploader_node_name, "requesting LAN file upload ticket");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/file-upload-tickets",
      nlohmann::json{
          {"uploader_node_name", uploader_node_name},
          {"assignment_id", assignment_id},
          {"target_node_name", target_node_name},
          {"target_relative_path", target_relative_path},
          {"sha256", sha256},
          {"size_bytes", size_bytes},
          {"if_missing", if_missing},
      },
      "file-upload-tickets/create");
}

nlohmann::json
HttpHostdBackend::ValidateFileUploadTicket(const std::string &target_node_name,
                                           const std::string &ticket_id) {
  EnsureSession(target_node_name, "validating LAN file upload ticket");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/file-upload-tickets/validate",
      nlohmann::json{{"ticket_id", ticket_id}}, "file-upload-tickets/validate");
}

nlohmann::json HttpHostdBackend::RequestFileBatchDownloadTicket(
    const std::string &node, const std::string &source,
    const std::vector<std::string> &paths, int assignment_id) {
  EnsureSession(node, "requesting LAN input batch ticket");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/file-transfer-tickets",
      {{"requester_node_name", node},
       {"requester_assignment_id", assignment_id},
       {"source_node_name", source},
       {"source_paths", paths},
       {"batch", true}},
      "file-transfer-tickets/create");
}

nlohmann::json
HttpHostdBackend::RequestFileBatchTicket(const std::string &uploader,
                                         const std::string &target,
                                         const nlohmann::json &manifest, int assignment_id) {
  EnsureSession(uploader, "requesting LAN batch upload ticket");
  const auto bytes = manifest.dump();
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/file-upload-tickets",
      {{"uploader_node_name", uploader},
       {"assignment_id", assignment_id},
       {"target_node_name", target},
       {"target_relative_path", "training/artifacts"},
       {"purpose", "batch-v1"},
       {"sha256", naim::ComputeSha256Hex(bytes)},
       {"size_bytes", bytes.size()},
       {"if_missing", true}},
      "file-upload-tickets/create");
}

nlohmann::json HttpHostdBackend::ExchangeTrainingUpload(
    const std::string& node, const nlohmann::json& input) {
  EnsureSession(node, "receiving a Training source upload");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/training-uploads/exchange", input, "training-uploads/exchange");
}

nlohmann::json HttpHostdBackend::ExchangeControllerCheck(
    const std::string &node, const nlohmann::json &input) {
  EnsureSession(node, "copying checked controller inputs");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/controller-checks/exchange", input, "controller-checks/exchange");
}

nlohmann::json
HttpHostdBackend::ExchangeTrainingBudget(const std::string &node,
                                         const nlohmann::json &input) {
  EnsureSession(node, "updating a Training GPU lease");
  return SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/training-budget/exchange", input,
      "training-budget/exchange");
}

void HttpHostdBackend::UpsertHostObservation(
    const naim::HostObservation &observation) {
  EnsureSession(observation.node_name, "uploading observation");
  auto payload = support_.BuildHostObservationPayload(observation);
  payload["runtime_capabilities"] = {{"training_executor", 1},
                                     {"training_budget", 0},
                                     {"training_artifact_files", 0},
                                     {"reader_checkpoint_comparison", 1},
                                     {"training_credentials", 1},
                                     {"training_storage_browser", 1}};
#if !defined(_WIN32)
  payload["runtime_capabilities"]["training_upload"] = 1;
#endif
#if defined(__linux__)
  payload["runtime_capabilities"]["training_lora_pair"] = LoraPairEnabled() ? 1 : 0;
  payload["runtime_capabilities"]["training_groups"] = TrainingGroupsEnabled() ? 1 : 0;
  payload["runtime_capabilities"]["training_groups_tls"] = TrainingGroupsTlsEnabled() ? 1 : 0;
  payload["runtime_capabilities"]["training_budget"] = 1;
  payload["runtime_capabilities"]["training_artifact_files"] = 1;
  payload["runtime_capabilities"]["training_input_cache"] = 2;
  payload["runtime_capabilities"]["training_workspace_release"] = 1;
  payload["runtime_capabilities"]["training_unpublished_work_release"] = 1;
  payload["runtime_capabilities"]["training_artifact_cleanup"] = 1;
  payload["runtime_capabilities"]["training_workspace_inspection"] = 1;
#endif
  SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/observations", payload, "observations/upsert");
}

void HttpHostdBackend::UpsertHostTelemetry(
    const naim::HostTelemetryFrame &frame) {
  EnsureSession(frame.node_name, "uploading telemetry");
  SendEncryptedControllerJsonRequest("/api/v1/hostd/telemetry",
                                     support_.BuildHostTelemetryPayload(frame),
                                     "telemetry/upsert");
}

void HttpHostdBackend::AppendEvent(const naim::EventRecord &event) {
  if (!event.node_name.empty()) {
    EnsureSession(event.node_name, "appending event");
  }
  SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/events",
      nlohmann::json{
          {"plane_name", event.plane_name},
          {"node_name", event.node_name},
          {"worker_name", event.worker_name},
          {"assignment_id", event.assignment_id.has_value()
                                ? nlohmann::json(*event.assignment_id)
                                : nlohmann::json(nullptr)},
          {"rollout_action_id", event.rollout_action_id.has_value()
                                    ? nlohmann::json(*event.rollout_action_id)
                                    : nlohmann::json(nullptr)},
          {"category", event.category},
          {"event_type", event.event_type},
          {"severity", event.severity},
          {"message", event.message},
          {"payload_json", event.payload_json},
      },
      "events/append");
}

void HttpHostdBackend::UpsertDiskRuntimeState(
    const naim::DiskRuntimeState &state) {
  EnsureSession(state.node_name, "upserting disk runtime state");
  SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/disk-runtime-state",
      support_.BuildDiskRuntimeStatePayload(state),
      "disk-runtime-state/upsert");
}

std::optional<naim::DiskRuntimeState>
HttpHostdBackend::LoadDiskRuntimeState(const std::string &disk_name,
                                       const std::string &node_name) {
  EnsureSession(node_name, "loading disk runtime state");
  const auto payload = SendEncryptedControllerJsonRequest(
      "/api/v1/hostd/disk-runtime-state/load",
      nlohmann::json{{"disk_name", disk_name}, {"node_name", node_name}},
      "disk-runtime-state/load");
  if (!payload.contains("runtime_state") ||
      payload["runtime_state"].is_null()) {
    return std::nullopt;
  }
  return support_.ParseDiskRuntimeStatePayload(payload["runtime_state"]);
}

bool HttpHostdBackend::IsRecoverableSessionErrorMessage(
    const std::string &message) {
  return message.find("invalid or missing host session") != std::string::npos ||
         message.find("stale or replayed host session request") !=
             std::string::npos;
}

bool IsOnboardingRegistrationNeededMessage(const std::string &message) {
  return message.find("host node is not registered") != std::string::npos ||
         message.find("registered host is missing public key") !=
             std::string::npos;
}

void HttpHostdBackend::ResetSessionState() {
  session_token_.clear();
  session_node_name_.clear();
  host_sequence_ = 0;
  controller_sequence_ = 0;
}

void HttpHostdBackend::RequireTrustedControlNode(
    const nlohmann::json &answer) const {
  const std::string fingerprint =
      JsonNullableStringOrEmpty(answer, "controller_public_key_fingerprint");
  if (trusted_controller_fingerprint_.empty() ||
      fingerprint == trusted_controller_fingerprint_) {
    return;
  }
  throw std::runtime_error(
      "This node does not accept the control node: " +
      (fingerprint.empty() ? std::string("it gave no key fingerprint")
                           : "its key fingerprint is " + fingerprint) +
      ", and the node trusts only " + trusted_controller_fingerprint_);
}

void HttpHostdBackend::EnsureRegistered(const std::string &node_name) {
  if (registration_attempted_) {
    return;
  }
  registration_attempted_ = true;
  if (onboarding_key_.empty()) {
    return;
  }
  if (!configured_node_name_.empty() && configured_node_name_ != node_name) {
    throw std::runtime_error(
        "configured hostd node name '" + configured_node_name_ +
        "' does not match requested node '" + node_name + "'");
  }
  const auto response = support_.SendControllerJsonRequest(
      controller_url_, "POST", "/api/v1/hostd/register",
      nlohmann::json{
          {"node_name", node_name},
          {"public_key_base64",
           naim::DerivePublicKeyBase64(private_key_base64_)},
          {"onboarding_key", onboarding_key_},
          {"transport_mode", "out"},
          {"execution_mode", "mixed"},
          {"capabilities_json",
           nlohmann::json{
               {"storage_root", storage_root_},
               {"transport",
                nlohmann::json{
                    {"preferred_control_transport", "http-long-poll"},
                    {"supported_control_transports",
                     nlohmann::json::array({"http-long-poll"})},
                    {"supports_keep_alive", true},
                    {"supports_long_poll", true},
                    {"supports_resumable_transfer", true},
                }},
           }
               .dump()},
          {"status_message",
           "registered via naim-node remote hostd onboarding"},
      });
  // The control node accepts the key only once, also if this node then refuses
  // the control node.
  onboarding_key_.clear();
  if (!onboarding_key_file_.empty()) {
    std::error_code error;
    const bool removed = std::filesystem::remove(onboarding_key_file_, error);
    if (error || !removed) {
      throw std::runtime_error(
          "host registered but onboarding key file could not be removed: " +
          onboarding_key_file_);
    }
    onboarding_key_file_.clear();
  }
  RequireTrustedControlNode(response);
}

std::string
HttpHostdBackend::BuildRequestAad(const std::string &message_type,
                                  const std::uint64_t sequence_number) const {
  return "request\n" + message_type + "\n" + session_node_name_ + "\n" +
         std::to_string(sequence_number);
}

std::string
HttpHostdBackend::BuildResponseAad(const std::string &message_type,
                                   const std::uint64_t sequence_number) const {
  return "response\n" + message_type + "\n" + session_node_name_ + "\n" +
         std::to_string(sequence_number);
}

nlohmann::json HttpHostdBackend::SendEncryptedControllerJsonRequest(
    const std::string &path, const nlohmann::json &payload,
    const std::string &message_type) {
  const std::lock_guard lock(session_mutex_);
  return RetryOnRecoverableSessionError(
      message_type, "recovering host session", [&]() {
        if (session_token_.empty()) {
          throw std::runtime_error("missing host session token");
        }
        host_sequence_ += 1;
        const naim::EncryptedEnvelope envelope = naim::EncryptEnvelopeBase64(
            payload.dump(), session_token_,
            BuildRequestAad(message_type, host_sequence_));
        const auto response = support_.SendControllerJsonRequest(
            controller_url_, "POST", path,
            nlohmann::json{
                {"encrypted", true},
                {"sequence_number", host_sequence_},
                {"nonce", envelope.nonce_base64},
                {"ciphertext", envelope.ciphertext_base64},
            },
            SessionHeaders());
        if (!response.value("encrypted", false)) {
          return response;
        }
        const std::uint64_t controller_sequence =
            response.value("sequence_number", static_cast<std::uint64_t>(0));
        if (controller_sequence <= controller_sequence_) {
          throw std::runtime_error(
              "stale or replayed controller session response");
        }
        const naim::EncryptedEnvelope response_envelope{
            response.value("nonce", std::string{}),
            response.value("ciphertext", std::string{}),
        };
        const std::string decrypted = naim::DecryptEnvelopeBase64(
            response_envelope, session_token_,
            BuildResponseAad(message_type, controller_sequence));
        controller_sequence_ = controller_sequence;
        return decrypted.empty() ? nlohmann::json::object()
                                 : nlohmann::json::parse(decrypted);
      });
}

void HttpHostdBackend::EnsureSession(const std::string &node_name,
                                     const std::string &status_message) {
  const std::lock_guard lock(session_mutex_);
  bool force_rekey = false;
  if (!session_token_.empty() &&
      (host_sequence_ >= SessionRekeyMessageLimit() ||
       controller_sequence_ >= SessionRekeyMessageLimit())) {
    ResetSessionState();
    force_rekey = true;
  }
  if (!session_token_.empty() && session_node_name_ == node_name) {
    try {
      SendEncryptedControllerJsonRequest(
          "/api/v1/hostd/session/heartbeat",
          HeartbeatPayload(controller_url_, node_name, status_message),
          "session/heartbeat");
      return;
    } catch (const std::exception &) {
      ResetSessionState();
    }
  }
  constexpr int kSessionOpenAttempts = 3;
  for (int attempt = 0; attempt < kSessionOpenAttempts; ++attempt) {
    const std::string nonce = naim::RandomTokenBase64(24);
    const std::string timestamp = std::to_string(std::time(nullptr));
    const std::string message = naim::HostSessionOpenMessage(
        node_name, client_id_, timestamp, nonce, force_rekey, true);
    const std::string signature =
        naim::SignDetachedBase64(message, private_key_base64_);
    nlohmann::json response;
    try {
      response = support_.SendControllerJsonRequest(
          controller_url_, "POST", "/api/v1/hostd/session/open",
          nlohmann::json{
              {"node_name", node_name},
              {"client_id", client_id_},
              {"timestamp", timestamp},
              {"nonce", nonce},
              {"signature", signature},
              {"force_rekey", force_rekey},
              {"supports_session_resume", true},
          });
    } catch (const std::exception &error) {
      if (onboarding_key_.empty() ||
          !IsOnboardingRegistrationNeededMessage(error.what())) {
        throw;
      }
      EnsureRegistered(node_name);
      response = support_.SendControllerJsonRequest(
          controller_url_, "POST", "/api/v1/hostd/session/open",
          nlohmann::json{
              {"node_name", node_name},
              {"client_id", client_id_},
              {"timestamp", timestamp},
              {"nonce", nonce},
              {"signature", signature},
              {"force_rekey", force_rekey},
              {"supports_session_resume", true},
          });
    }
    RequireTrustedControlNode(response);
    session_token_ = response.value("session_token", std::string{});
    session_node_name_ = node_name;
    host_sequence_ =
        response.value("host_sequence", static_cast<std::uint64_t>(0));
    controller_sequence_ =
        response.value("controller_sequence", static_cast<std::uint64_t>(0));
    try {
      SendEncryptedControllerJsonRequest(
          "/api/v1/hostd/session/heartbeat",
          HeartbeatPayload(controller_url_, node_name, status_message),
          "session/heartbeat");
      return;
    } catch (const std::exception &error) {
      const bool recoverable = IsRecoverableSessionErrorMessage(error.what());
      ResetSessionState();
      if (!recoverable || attempt + 1 >= kSessionOpenAttempts) {
        throw;
      }
      std::this_thread::sleep_for(
          std::chrono::milliseconds(25 * (attempt + 1)));
    }
  }
}

std::map<std::string, std::string> HttpHostdBackend::SessionHeaders() const {
  if (session_token_.empty()) {
    return {};
  }
  return {
      {"X-Naim-Host-Session", session_token_},
      {"X-Naim-Host-Node", session_node_name_},
  };
}

template <typename Fn>
nlohmann::json HttpHostdBackend::RetryOnRecoverableSessionError(
    const std::string &message_type, const char *recovery_status_message,
    Fn &&fn) {
  constexpr int kMaxAttempts = 5;
  for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
    try {
      return fn();
    } catch (const std::exception &error) {
      if (session_node_name_.empty() || message_type == "session/heartbeat" ||
          !IsRecoverableSessionErrorMessage(error.what()) ||
          attempt + 1 >= kMaxAttempts) {
        throw;
      }
      const std::string node_name = session_node_name_;
      ResetSessionState();
      EnsureSession(node_name, recovery_status_message);
      std::this_thread::sleep_for(
          std::chrono::milliseconds(25 * (attempt + 1)));
    }
  }
  throw std::runtime_error("unreachable host session retry state");
}

} // namespace naim::hostd
