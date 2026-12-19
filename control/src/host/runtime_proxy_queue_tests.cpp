#include <chrono>
#include <functional>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "naim/control/host/runtime_proxy_queue.h"
#include "naim/control/host/runtime_proxy_stream.h"
#include "naim/http/scoped_interaction_client_cancellation.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

using naim::HostAssignmentStatus;
using naim::ScopedInteractionClientCancellation;
using naim::controller::RuntimeProxyQueue;
using naim::controller::RuntimeProxyRequest;
using naim::controller::RuntimeProxyStream;
using naim::controller::RuntimeResult;
using naim::controller::ServiceOutcome;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

RuntimeProxyRequest MakeRequest(const std::string& id) {
  RuntimeProxyRequest request;
  request.target.host = "127.0.0.1";
  request.target.port = 18000;
  request.target.node_name = "worker-a";
  request.method = "POST";
  request.path = "/v1/sync";
  request.body = "{}";
  request.headers = {{"Content-Type", "application/json"}};
  request.policy = "skills";
  request.queue_name = "skills:maglev";
  request.request_id = id;
  request.subject = "skills runtime";
  request.timeout = std::chrono::seconds(20);
  return request;
}

// The node: takes the next assignment and reports its result.
class Node final {
 public:
  Node(const std::string& db_path, HostAssignmentStatus status, const std::string& message,
       const json& progress)
      : worker_([=, this] {
          naim::ControllerStore store(db_path);
          const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10);
          while (std::chrono::steady_clock::now() < end) {
            const auto claimed = store.ClaimNextHostAssignment("worker-a");
            if (claimed.has_value()) {
              assignment_ = *claimed;
              store.UpdateHostAssignmentProgress(claimed->id, progress.dump());
              store.TransitionClaimedHostAssignment(claimed->id, status, message);
              return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
          }
        }) {}

  const naim::HostAssignment& assignment() {
    if (worker_.joinable()) {
      worker_.join();
    }
    return assignment_;
  }

 private:
  naim::HostAssignment assignment_;
  std::jthread worker_;
};

void ExpectFailure(const RuntimeResult& result, ServiceOutcome outcome, const std::string& code,
                   const std::string& message) {
  const auto* local = result.local();
  Expect(local != nullptr && local->outcome == outcome &&
             local->payload == json{{"status", "error"}, {"code", code}, {"message", message}},
         "expected " + code + ", got " + result.AsAnswer().body);
}

void TestRefusals(const std::string& db_path) {
  auto request = MakeRequest("refused");
  request.target.host = "10.0.0.7";
  ExpectFailure(RuntimeProxyQueue(db_path).Send(request), ServiceOutcome::UpstreamFailure,
                "skills_runtime_proxy_target_rejected",
                "hostd skills runtime proxy only accepts node-local loopback targets");
  request.target.node_name.clear();
  ExpectFailure(RuntimeProxyQueue(db_path).Send(request), ServiceOutcome::UpstreamFailure,
                "skills_runtime_proxy_route_missing",
                "skills runtime target requires hostd proxy routing but has no node binding");
}

void TestAnswer(const std::string& db_path) {
  auto request = MakeRequest("answer");
  request.plane_name = "maglev";
  request.binary_body = true;
  request.decode_chunks = true;
  Node node(db_path, HostAssignmentStatus::Applied, "",
            {{"response",
              {{"status_code", 201},
               {"content_type", "text/plain"},
               {"headers", {{"Transfer-Encoding", "chunked"}, {"X-Runtime", "a"}}},
               {"body", "3;x=y\r\nabc\r\n2\r\nde\r\n0\r\n\r\n"}}}});
  const auto result = RuntimeProxyQueue(db_path).Send(request);
  const auto answer = result.AsAnswer();
  Expect(result.local() == nullptr && answer.status_code == 201 && answer.body == "abcde" &&
             answer.headers == std::map<std::string, std::string>{{"Content-Type", "text/plain"},
                                                                  {"X-Runtime", "a"}},
         "wrong answer: " + answer.body);
  Expect(node.assignment().plane_name == "runtime-http-proxy:skills:maglev:answer" &&
             node.assignment().max_attempts == 1 &&
             json::parse(node.assignment().desired_state_json) ==
                 json{{"target_host", "127.0.0.1"},
                      {"target_port", 18000},
                      {"method", "POST"},
                      {"path", "/v1/sync"},
                      {"body_base64", "e30="},
                      {"headers", json::array({{"Content-Type", "application/json"}})},
                      {"request_id", "answer"},
                      {"policy", "skills"},
                      {"plane_name", "maglev"}},
         "wrong assignment: " + node.assignment().desired_state_json);
}

void TestFailures(const std::string& db_path) {
  {
    Node node(db_path, HostAssignmentStatus::Failed, "", json::object());
    ExpectFailure(RuntimeProxyQueue(db_path).Send(MakeRequest("failed")),
                  ServiceOutcome::UpstreamFailure, "skills_runtime_proxy_failed",
                  "hostd skills runtime proxy request failed");
  }
  {
    Node node(db_path, HostAssignmentStatus::Applied, "", json::object());
    ExpectFailure(RuntimeProxyQueue(db_path).Send(MakeRequest("empty")),
                  ServiceOutcome::UpstreamFailure, "skills_runtime_proxy_response_missing",
                  "hostd skills runtime proxy did not return an upstream response");
  }
  auto request = MakeRequest("slow");
  request.timeout = std::chrono::milliseconds(1);
  const auto result = RuntimeProxyQueue(db_path).Send(request);
  ExpectFailure(result, ServiceOutcome::UpstreamTimeout, "skills_runtime_proxy_timeout",
                "timed out waiting for hostd skills runtime proxy response");
  Expect(result.AsAnswer().status_code == 504, "a timeout must be 504");
  naim::ControllerStore store(db_path);
  const auto assignments =
      store.LoadHostAssignments("worker-a", std::nullopt, "runtime-http-proxy:skills:maglev:slow");
  Expect(assignments.size() == 1 &&
             assignments.front().status == HostAssignmentStatus::Superseded &&
             assignments.front().status_message == "superseded after skills runtime proxy timeout",
         "the node can still start the request after the timeout");
}

void TestCallerLeft(const std::string& db_path) {
  const std::function<bool()> left = [] { return true; };
  const ScopedInteractionClientCancellation cancellation(left);
  bool stopped = false;
  try {
    (void)RuntimeProxyQueue(db_path).Send(MakeRequest("left"));
  } catch (const std::runtime_error&) {
    stopped = true;
  }
  Expect(stopped, "the queue waits for a caller that left");
  const auto assignments = naim::ControllerStore(db_path).LoadHostAssignments(
      "worker-a", std::nullopt, "runtime-http-proxy:skills:maglev:left");
  Expect(assignments.size() == 1 &&
             assignments.front().status == HostAssignmentStatus::Superseded,
         "the node can still start the request of a caller that left");
  RuntimeProxyStream stream(db_path, MakeRequest("left-stream"));
  stopped = false;
  try {
    (void)stream.Read();
  } catch (const std::runtime_error&) {
    stopped = true;
  }
  stream.Close();
  Expect(stopped, "the stream waits for a caller that left");
}

void TestStream(const std::string& db_path) {
  const auto part = [](int sequence, const std::string& text) {
    return json{
        {"seq", sequence},
        {"bytes", naim::EncodeBytesBase64(std::vector<unsigned char>(text.begin(), text.end()))}};
  };
  RuntimeProxyStream stream(db_path, MakeRequest("stream"));
  naim::ControllerStore store(db_path);
  const auto claimed = store.ClaimNextHostAssignment("worker-a");
  Expect(claimed.has_value() && json::parse(claimed->desired_state_json).at("stream") == true,
         "the node did not get the stream");
  const auto report = [&](const json& parts, bool complete, int last) {
    store.UpdateHostAssignmentProgress(
        claimed->id,
        json{{"stream",
              {{"version", 1}, {"chunks", parts}, {"complete", complete}, {"last_sequence", last}}}}
            .dump());
  };
  report(json::array({part(1, "ab"), part(2, "c")}), false, 2);
  Expect(stream.Read() == "abc", "the first parts are wrong");
  report(json::array({part(2, "c"), part(3, "d")}), true, 3);
  Expect(stream.Read() == "d", "a part came two times");
  report(json::array({part(3, "d")}), true, 3);
  Expect(stream.Read().empty(), "the stream has no end");
  stream.Close();
  Expect(store.LoadHostAssignment(claimed->id)->status == HostAssignmentStatus::Failed,
         "the assignment of a closed stream is open");

  RuntimeProxyStream gap(db_path, MakeRequest("gap"));
  const auto second = store.ClaimNextHostAssignment("worker-a");
  store.UpdateHostAssignmentProgress(
      second->id,
      json{{"stream", {{"version", 1}, {"chunks", json::array({part(2, "x")})}}}}.dump());
  std::string error;
  try {
    (void)gap.Read();
  } catch (const std::runtime_error& refused) {
    error = refused.what();
  }
  Expect(error == "hostd stream sequence gap", "a missing part was accepted");
}

}  // namespace

int runtime_proxy_queue_tests() {
  naim::InitializeCrypto();
  const TestFolder folder("runtime-proxy");
  const auto db_path = folder.DatabasePath();
  naim::ControllerStore(db_path).Initialize();
  TestRefusals(db_path);
  TestAnswer(db_path);
  TestFailures(db_path);
  TestStream(db_path);
  TestCallerLeft(db_path);
  std::cout << "runtime proxy queue tests passed\n";
  return 0;
}
