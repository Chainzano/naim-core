#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "naim/host/backend/http_hostd_backend.h"
#include "naim/security/crypto_utils.h"
#include "naim/security/host_session_protocol.h"

namespace {

void Expect(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class FakeHttpHostdBackendSupport final
    : public naim::hostd::IHttpHostdBackendSupport {
public:
  struct ActiveRequest {
    explicit ActiveRequest(std::atomic_int &active) : active(active) {
      active.fetch_add(1);
    }
    ~ActiveRequest() { active.fetch_sub(1); }
    std::atomic_int &active;
  };

  nlohmann::json SendControllerJsonRequest(
      const std::string &, const std::string &method, const std::string &path,
      const nlohmann::json &payload,
      const std::map<std::string, std::string> &headers = {}) const override {
    ActiveRequest active_guard(active_requests);
    const int active = active_requests.load();
    int observed = max_active_requests.load();
    while (observed < active &&
           !max_active_requests.compare_exchange_weak(observed, active)) {
    }
    if (request_delay.count() > 0) {
      std::this_thread::sleep_for(request_delay);
    }
    const std::lock_guard lock(requests_mutex);
    requests.push_back(Request{method, path, headers});
    if (path == "/api/v1/hostd/assignments/next") {
      const auto sequence = payload.value("sequence_number", std::uint64_t{0});
      const naim::EncryptedEnvelope envelope{
          payload.value("nonce", std::string{}),
          payload.value("ciphertext", std::string{}),
      };
      const auto decrypted = naim::DecryptEnvelopeBase64(
          envelope, session_token,
          "request\nassignments/next\nbuildhost\n" + std::to_string(sequence));
      assignment_wait_ms = nlohmann::json::parse(decrypted).value("wait_ms", 0);
      assignment_control_only = nlohmann::json::parse(decrypted).value("control_only", false);
      assignment_busy_plane =
          nlohmann::json::parse(decrypted).value("busy_plane", std::string{});
      assignment_workspace_release_allowed =
          nlohmann::json::parse(decrypted).value("workspace_release_allowed",
                                                 true);
      assignment_download_allowed =
          nlohmann::json::parse(decrypted).value("download_allowed", true);
    }
    if (path == "/api/v1/hostd/register") {
      if (payload.value("onboarding_key", "") != expected_onboarding_key)
        throw std::runtime_error("unexpected onboarding key");
      registered = true;
      return nlohmann::json{
          {"status", "registered"},
          {"controller_public_key_fingerprint", registration_fingerprint}};
    }
    if (path == "/api/v1/hostd/session/open") {
      const auto client = payload.at("client_id").get<std::string>();
      Expect(client.size() == 32, "session open requires a client identifier");
      const auto proof = naim::HostSessionOpenMessage(
          payload.at("node_name"), client, payload.at("timestamp"),
          payload.at("nonce"), payload.value("force_rekey", false),
          payload.value("supports_session_resume", true));
      Expect(public_key.empty() ||
                 naim::VerifyDetachedBase64(proof, payload.at("signature"),
                                            public_key),
             "session proof must bind client identity and rotation options");
      session_clients.push_back(client);
      if (session_open_requires_registration && !registered)
        throw std::runtime_error("host node is not registered");
      return nlohmann::json{
          {"service", "naim-controller"}, {"node_name", "buildhost"},
          {"session_state", "connected"}, {"session_token", session_token},
          {"controller_sequence", 0},
          {"controller_public_key_fingerprint", session_fingerprint},
      };
    }
    if (path == "/api/v1/hostd/session/heartbeat" &&
        heartbeat_session_failures_remaining > 0) {
      heartbeat_session_failures_remaining -= 1;
      throw std::runtime_error("invalid or missing host session");
    }
    if (path.ends_with("/progress")) return nlohmann::json{{"updated", progress_updated}};
    return nlohmann::json{{"status", "ok"}};
  }

  naim::HostAssignment
  ParseAssignmentPayload(const nlohmann::json &) const override {
    return {};
  }

  nlohmann::json
  BuildHostObservationPayload(const naim::HostObservation &) const override {
    return nlohmann::json::object();
  }

  nlohmann::json
  BuildHostTelemetryPayload(const naim::HostTelemetryFrame &) const override {
    return nlohmann::json::object();
  }

  nlohmann::json
  BuildDiskRuntimeStatePayload(const naim::DiskRuntimeState &) const override {
    return nlohmann::json::object();
  }

  naim::DiskRuntimeState
  ParseDiskRuntimeStatePayload(const nlohmann::json &) const override {
    return {};
  }

  std::string Trim(const std::string &value) const override { return value; }

  struct Request {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers;
  };

  std::string public_key;
  mutable std::vector<std::string> session_clients;
  bool progress_updated = true;
  std::string session_token = naim::RandomTokenBase64(32);
  mutable int heartbeat_session_failures_remaining = 0;
  std::string expected_onboarding_key;
  bool session_open_requires_registration = false;
  mutable bool registered = false;
  nlohmann::json registration_fingerprint;
  nlohmann::json session_fingerprint;
  std::chrono::milliseconds request_delay{0};
  mutable std::atomic_int active_requests{0};
  mutable std::atomic_int max_active_requests{0};
  mutable int assignment_wait_ms = 0;
  mutable bool assignment_control_only = false;
  mutable std::string assignment_busy_plane;
  mutable bool assignment_workspace_release_allowed = true;
  mutable bool assignment_download_allowed = true;
  mutable std::mutex requests_mutex;
  mutable std::vector<Request> requests;
};

void TestClientIdentityIsStableAndIndependent() {
  const auto keys = naim::GenerateSigningKeypair();
  FakeHttpHostdBackendSupport support;
  support.public_key = keys.public_key_base64;
  naim::hostd::HttpHostdBackend first("http://controller",
                                      keys.private_key_base64, "", "", "",
                                      "buildhost", "/storage", support);
  naim::hostd::HttpHostdBackend second("http://controller",
                                       keys.private_key_base64, "", "", "",
                                       "buildhost", "/storage", support);
  first.UpdateHostAssignmentProgress(1, {{"phase", "running"}});
  support.heartbeat_session_failures_remaining = 1;
  first.UpdateHostAssignmentProgress(1, {{"phase", "running"}});
  // Force the normal session renewal path without sharing this client's state.
  second.UpdateHostAssignmentProgress(2, {{"phase", "running"}});
  Expect(support.session_clients.size() >= 2 &&
             support.session_clients.front() != support.session_clients.back(),
         "separate backend objects must not reuse a worker client's session "
         "space");
  for (std::size_t i = 1; i + 1 < support.session_clients.size(); ++i)
    Expect(support.session_clients[i] == support.session_clients.front(),
           "renewing one backend must preserve its client identity");
}

void TestProgressRequiresControllerAcknowledgement() {
  const auto keypair = naim::GenerateSigningKeypair();
  FakeHttpHostdBackendSupport support;
  naim::hostd::HttpHostdBackend backend("http://controller", keypair.private_key_base64, "", "", "", "buildhost", "/storage", support);
  support.progress_updated = false;
  Expect(!backend.UpdateHostAssignmentProgress(42, nlohmann::json{{"phase", "running"}}),
         "rejected progress must not advance the supervisor cursor");
  support.progress_updated = true;
  Expect(backend.UpdateHostAssignmentProgress(42, nlohmann::json{{"phase", "running"}}),
         "accepted progress must acknowledge the supervisor");
}

void TestTransitionOpensSessionWhenNeeded() {
  const auto keypair = naim::GenerateSigningKeypair();
  FakeHttpHostdBackendSupport support;
  naim::hostd::HttpHostdBackend backend("http://controller",
                                        keypair.private_key_base64, "", "", "",
                                        "buildhost", "/storage", support);

  Expect(backend.TransitionClaimedHostAssignment(
             42, naim::HostAssignmentStatus::Applied, "applied"),
         "transition should succeed");

  Expect(support.requests.size() == 3,
         "transition should open session, heartbeat, and post status");
  Expect(
      support.requests[0].path == "/api/v1/hostd/session/open",
      "transition should open a host session before encrypted status update");
  Expect(support.requests[1].path == "/api/v1/hostd/session/heartbeat",
         "transition should heartbeat the new host session");
  Expect(support.requests[2].path == "/api/v1/hostd/assignments/42/applied",
         "transition should post the assignment status");
  Expect(support.requests[2].headers.count("X-Naim-Host-Session") == 1,
         "assignment transition should include host session header");
}

void TestAssignmentClaimUsesLongPollWindow() {
  const auto keypair = naim::GenerateSigningKeypair();
  FakeHttpHostdBackendSupport support;
  naim::hostd::HttpHostdBackend backend("http://controller",
                                        keypair.private_key_base64, "", "", "",
                                        "buildhost", "/storage", support);

  Expect(!backend.ClaimNextHostAssignment("buildhost").has_value(),
         "empty assignment response should remain empty");
  Expect(support.assignment_wait_ms == 30000,
         "hostd should keep one assignment request open for 30 seconds");
  Expect(!support.assignment_control_only, "ordinary claims must permit work");
  Expect(!backend.ClaimNextHostAssignment("buildhost", true).has_value() &&
             support.assignment_control_only && support.assignment_wait_ms == 1000,
         "the authenticated claim did not carry its control-only selector");
  Expect(!backend.ClaimNextHostAssignment("buildhost", false, false).has_value() &&
             !support.assignment_workspace_release_allowed &&
             !support.assignment_control_only,
         "a full maintenance pool also disabled ordinary training claims");
  Expect(support.assignment_download_allowed &&
             !backend.ClaimNextHostAssignment("buildhost", false, true, false)
                  .has_value() &&
             !support.assignment_download_allowed,
         "a claim during a model download did not exclude other downloads");
  Expect(support.assignment_busy_plane.empty(),
         "an ordinary claim had a busy plane");
  Expect(!backend.ClaimRuntimeRequest("buildhost", "main").has_value() &&
             support.assignment_busy_plane == "main" &&
             support.assignment_control_only &&
             !support.assignment_workspace_release_allowed &&
             support.assignment_wait_ms == 1000,
         "a request claim during an update did not carry its limits");
}

void TestTransitionReopensSessionWhenPostOpenHeartbeatFails() {
  const auto keypair = naim::GenerateSigningKeypair();
  FakeHttpHostdBackendSupport support;
  support.heartbeat_session_failures_remaining = 1;
  naim::hostd::HttpHostdBackend backend("http://controller",
                                        keypair.private_key_base64, "", "", "",
                                        "buildhost", "/storage", support);

  Expect(backend.TransitionClaimedHostAssignment(
             42, naim::HostAssignmentStatus::Applied, "applied"),
         "transition should recover from a stale post-open session heartbeat");

  Expect(support.requests.size() == 5,
         "transition should reopen session after heartbeat failure");
  Expect(support.requests[0].path == "/api/v1/hostd/session/open",
         "first request should open a host session");
  Expect(support.requests[1].path == "/api/v1/hostd/session/heartbeat",
         "second request should validate the opened session");
  Expect(support.requests[2].path == "/api/v1/hostd/session/open",
         "backend should reopen after recoverable heartbeat failure");
  Expect(support.requests[3].path == "/api/v1/hostd/session/heartbeat",
         "backend should heartbeat the reopened session");
  Expect(support.requests[4].path == "/api/v1/hostd/assignments/42/applied",
         "transition should continue after session recovery");
}

void TestConcurrentCallsSerializeEncryptedSessionTransport() {
  const auto keypair = naim::GenerateSigningKeypair();
  FakeHttpHostdBackendSupport support;
  support.request_delay = std::chrono::milliseconds(5);
  naim::hostd::HttpHostdBackend backend("http://controller",
                                        keypair.private_key_base64, "", "", "",
                                        "buildhost", "/storage", support);

  std::atomic_int failures{0};
  std::vector<std::thread> workers;
  for (int index = 0; index < 8; ++index) {
    workers.emplace_back([&] {
      try {
        naim::HostObservation observation;
        observation.node_name = "buildhost";
        backend.UpsertHostObservation(observation);
      } catch (...) {
        failures.fetch_add(1);
      }
    });
  }
  for (auto &worker : workers) {
    worker.join();
  }

  Expect(failures.load() == 0, "concurrent hostd calls should all succeed");
  Expect(support.max_active_requests.load() == 1,
         "encrypted host session transport must preserve request sequence "
         "ordering");
  const auto session_opens =
      std::count_if(support.requests.begin(), support.requests.end(),
                    [](const auto &request) {
                      return request.path == "/api/v1/hostd/session/open";
                    });
  Expect(session_opens == 1,
         "concurrent calls should share one opened host session");
}

void TestOnboardingFileIsConsumedAfterRegistration() {
  namespace fs = std::filesystem;
  const auto keypair = naim::GenerateSigningKeypair();
  FakeHttpHostdBackendSupport support;
  support.expected_onboarding_key = "one-time-hostd-key";
  support.session_open_requires_registration = true;
  const std::string own(64, 'a');
  support.registration_fingerprint = own;
  support.session_fingerprint = own;
  const auto secret_path =
      fs::temp_directory_path() / "naim-hostd-onboarding-key-test";
  {
    std::ofstream output(secret_path);
    output << support.expected_onboarding_key << '\n';
  }
  naim::hostd::HttpHostdBackend refusing(
      "http://controller", keypair.private_key_base64, std::string(64, 'b'),
      support.expected_onboarding_key, secret_path.string(), "buildhost", "/storage",
      support);

  naim::HostObservation observation;
  observation.node_name = "buildhost";
  bool refused = false;
  try {
    refusing.UpsertHostObservation(observation);
  } catch (const std::runtime_error &) {
    refused = true;
  }
  Expect(refused, "hostd should refuse a control node that it does not trust");
  Expect(support.registered, "hostd should register with the onboarding key");
  Expect(!fs::exists(secret_path),
         "hostd should remove a used onboarding key file, also if it refuses "
         "the control node");

  // The operator corrects the trusted fingerprint. The key is not necessary.
  naim::hostd::HttpHostdBackend corrected("http://controller",
                                          keypair.private_key_base64, own, "", "",
                                          "buildhost", "/storage", support);
  corrected.UpsertHostObservation(observation);
  Expect(support.requests.back().path == "/api/v1/hostd/observations",
         "hostd should report after the correction of its trusted fingerprint");
}

// The message of the refusal, or an empty text if the node reported.
std::string ReportWithTrustedFingerprint(
    const FakeHttpHostdBackendSupport &support, const std::string &trusted) {
  const auto keypair = naim::GenerateSigningKeypair();
  naim::hostd::HttpHostdBackend backend(
      "http://controller", keypair.private_key_base64, trusted,
      support.expected_onboarding_key, "", "buildhost", "/storage", support);
  naim::HostObservation observation;
  observation.node_name = "buildhost";
  try {
    backend.UpsertHostObservation(observation);
  } catch (const std::runtime_error &error) {
    return error.what();
  }
  return {};
}

void TestTrustedControlNodeFingerprint() {
  const std::string own(64, 'a');
  const std::string other(64, 'b');
  const auto sent = [](const FakeHttpHostdBackendSupport &support) {
    return support.requests.back().path;
  };
  for (const auto &given :
       {nlohmann::json(own), nlohmann::json(), nlohmann::json("")}) {
    FakeHttpHostdBackendSupport support;
    support.session_fingerprint = given;
    Expect(ReportWithTrustedFingerprint(support, "").empty(),
           "a node without a trusted fingerprint must report");
    const auto refusal = ReportWithTrustedFingerprint(support, other);
    Expect(sent(support) == "/api/v1/hostd/session/open",
           "the node used a session of a control node that it does not trust");
    Expect(refusal.find(other) != std::string::npos &&
               refusal.find(given == own ? own : "gave no key fingerprint") !=
                   std::string::npos,
           "the refusal must name the two fingerprints: " + refusal);
  }
  FakeHttpHostdBackendSupport trusted;
  trusted.session_fingerprint = own;
  Expect(ReportWithTrustedFingerprint(trusted, own).empty() &&
             sent(trusted) == "/api/v1/hostd/observations",
         "a node with the right fingerprint must report");

  FakeHttpHostdBackendSupport onboarding;
  onboarding.expected_onboarding_key = "one-time-hostd-key";
  onboarding.session_open_requires_registration = true;
  onboarding.session_fingerprint = own;
  Expect(!ReportWithTrustedFingerprint(onboarding, own).empty() &&
             sent(onboarding) == "/api/v1/hostd/register",
         "a registration without a fingerprint must stop a node that trusts one");
  onboarding.registered = false;
  onboarding.registration_fingerprint = own;
  Expect(ReportWithTrustedFingerprint(onboarding, own).empty(),
         "a registration with the right fingerprint must continue");
}

} // namespace

int http_hostd_backend_tests() {
  TestClientIdentityIsStableAndIndependent();
  TestProgressRequiresControllerAcknowledgement();
  TestAssignmentClaimUsesLongPollWindow();
  std::cout << "ok: http-hostd-backend-assignment-long-poll\n";
  TestTransitionOpensSessionWhenNeeded();
  std::cout << "ok: http-hostd-backend-transition-opens-session\n";
  TestTransitionReopensSessionWhenPostOpenHeartbeatFails();
  std::cout << "ok: http-hostd-backend-post-open-heartbeat-recovery\n";
  TestConcurrentCallsSerializeEncryptedSessionTransport();
  std::cout << "ok: http-hostd-backend-concurrent-session-ordering\n";
  TestOnboardingFileIsConsumedAfterRegistration();
  std::cout << "ok: http-hostd-backend-consumes-onboarding-file\n";
  TestTrustedControlNodeFingerprint();
  std::cout << "ok: http-hostd-backend-trusted-control-node\n";
  return 0;
}
