#include <httplib.h>

#include <chrono>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "naim/client/client.h"
#include "naim/client/client_refused_error.h"
#include "naim/client/client_request_error.h"
#include "naim/client/client_transport_error.h"
#include "naim/client/merge_patch.h"
#include "naim/client/model_deletion.h"
#include "naim/client/plane_editor.h"

namespace {

using namespace std::chrono_literals;
using naim::client::Client;
using naim::client::ClientRefusedError;
using naim::client::ClientRequestError;
using naim::client::ClientTransportError;
using naim::client::MergePatch;
using naim::client::ModelDeletion;
using naim::client::PlaneEditor;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("client_steps_tests: " + message);
  }
}

template <typename Error, typename Work>
bool Throws(const Work& work) {
  try {
    work();
  } catch (const Error&) {
    return true;
  }
  return false;
}

// A controller that gives the answers of a route one after the other. The last
// one stays.
class Controller final {
 public:
  struct Answer {
    json body;
    int status = 200;
  };

  Controller() {
    const auto handler = [this](const httplib::Request& request, httplib::Response& response) {
      const auto route = request.method + " " + request.path;
      requests.emplace_back(route, json::parse(request.body, nullptr, false));
      auto& list = answers[route];
      const auto answer = list.empty() ? Answer{json::object(), 404} : list.front();
      if (list.size() > 1) {
        list.erase(list.begin());
      }
      response.status = answer.status;
      response.set_content(answer.body.dump(), "application/json");
    };
    server_.Get(".*", handler);
    server_.Post(".*", handler);
    server_.Patch(".*", handler);
    server_.Delete(".*", handler);
    port_ = server_.bind_to_any_port("127.0.0.1");
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }
  ~Controller() {
    server_.stop();
    thread_.join();
  }

  Client Connect() const { return Client("http://127.0.0.1:" + std::to_string(port_), {}); }

  // The client sends one request at a time.
  std::map<std::string, std::vector<Answer>> answers;
  std::vector<std::pair<std::string, json>> requests;

 private:
  httplib::Server server_;
  int port_ = 0;
  std::thread thread_;
};

void TestMergePatch() {
  const json before{{"a", 1}, {"b", {{"c", 1}, {"d", {1, 2}}}}, {"e", nullptr}, {"f", {{"g", 1}}}};
  const json after{{"a", 1}, {"b", {{"c", 2}, {"d", {1}}}}, {"e", nullptr}, {"h", {{"i", true}}}};
  const auto patch = MergePatch::Build(before, after);
  Expect(patch == json{{"b", {{"c", 2}, {"d", {1}}}}, {"f", nullptr}, {"h", {{"i", true}}}},
         "wrong patch: " + patch.dump());
  auto result = before;
  result.merge_patch(patch);
  Expect(result == after, "the patch makes another state");
  Expect(MergePatch::Build(after, after) == json::object(), "equal states have a patch");
}

void TestPlaneEditor() {
  Controller controller;
  const auto client = controller.Connect();
  const PlaneEditor editor(client);
  const std::string get = "GET /api/v1/planes/a";
  const std::string check = "POST /api/v1/plane-editor/validation";
  const std::string update = "PATCH /api/v1/planes/a";
  const json desired{{"plane_name", "a"}, {"size", 1}};

  Expect(Throws<ClientRefusedError>([&] { editor.Load("a"); }), "an unknown plane has a state");
  controller.answers[get] = {{json{{"desired_generation", 7}}}};
  Expect(Throws<ClientTransportError>([&] { editor.Load("a"); }), "a plane without a state");
  controller.answers[get] = {{json{{"desired_state_v2", desired}, {"desired_generation", 7}}}};
  const auto state = editor.Load("a");
  Expect(state.plane == "a" && state.generation == 7 && state.desired_state == desired,
         "wrong state of the plane");

  Expect(Throws<ClientRequestError>([&] {
           PlaneEditor::Patch(state, {{"plane_name", "a"}, {"size", nullptr}});
         }),
         "a patch cannot set null");
  const auto patch = PlaneEditor::Patch(state, {{"plane_name", "a"}, {"size", 2}});
  Expect(patch == json{{"size", 2}}, "wrong patch: " + patch.dump());

  controller.answers[check] = {
      {json{{"valid", true},
            {"warnings", {{{"message", "Data stays."}, {"detaches_data", true}}}}}},
      {json{{"valid", false}, {"errors", {"too many", {{"path", "/size"}}}}}}};
  const auto detaches = editor.Check(state, patch);
  Expect(detaches.warnings == std::vector<std::string>{"Data stays."} &&
             !detaches.Permits(false) && detaches.Permits(true),
         "the loss of the data needs no permission");
  const auto wrong = editor.Check(state, patch);
  Expect(!wrong.Permits(true) && wrong.errors.size() == 2 && wrong.errors.front() == "too many",
         "a wrong change is permitted");
  Expect(controller.requests.back().second == json{{"plane_name", "a"}, {"patch", patch}},
         "wrong question for the check");

  controller.answers[update] = {{json{{"restart_required", true}}},
                                {json{{"message", "conflict"}}, 409}};
  const auto saved = editor.Save(state, patch);
  Expect(saved.saved && saved.restart_required && saved.answer.status == 200 &&
             controller.requests.back().second ==
                 json{{"patch", patch}, {"expected_generation", 7}},
         "the change is not saved");
  Expect(Throws<ClientRefusedError>([&] { editor.Save(state, patch); }),
         "a refused change is saved");
  controller.answers[get] = {
      {json{{"desired_state_v2", {{"plane_name", "a"}, {"size", 3}}}, {"desired_generation", 7}}}};
  controller.requests.clear();
  Expect(!editor.Save(state, patch).saved && controller.requests.size() == 1,
         "the change of another user is lost");

  controller.answers["POST /api/v1/planes/a/restart"] = {{json{{"restarted", true}}}};
  Expect(editor.Restart("a").Json().at("restarted") == true, "the plane does not restart");
}

void TestModelDeletion() {
  Controller controller;
  const auto client = controller.Connect();
  const std::string start = "DELETE /api/v1/model-library";
  const std::string jobs = "GET /api/v1/model-library/jobs";
  const std::string status = "POST /api/v1/model-library/deletion-status";
  const auto wait = [&] { return ModelDeletion(client, "m", 1ms).Wait(); };
  const auto job = [](const std::string& state) {
    return Controller::Answer{
        {{"jobs", {{{"id", "other"}, {"status", "failed"}}, {{"id", "j"}, {"status", state}}}}}};
  };

  Expect(Throws<ClientRefusedError>(wait), "a refused deletion starts");
  controller.answers[start] = {{json{{"state", "queued"}}}};
  Expect(Throws<ClientTransportError>(wait), "a deletion without an id starts");

  controller.answers[start] = {{json{{"job", {{"id", "j"}}}}, 202}};
  controller.answers[jobs] = {job("queued"), {json::object(), 500}, job("completed")};
  auto result = wait();
  Expect(result.completed && result.deletion.at("id") == "j", "the deletion does not end");
  controller.answers[jobs] = {job("failed")};
  Expect(!wait().completed, "a failed deletion is completed");
  controller.answers[jobs] = {{json{{"jobs", json::array()}}}};
  Expect(Throws<ClientTransportError>(wait), "a lost deletion is completed");
  controller.answers[jobs] = {{json::object(), 403}};
  Expect(Throws<ClientRefusedError>(wait), "the client asks again after a refusal");
  controller.answers[jobs] = {{json::object(), 500}};
  controller.requests.clear();
  Expect(Throws<ClientTransportError>(wait) && controller.requests.size() == 11,
         "the client does not stop after ten errors");

  controller.answers[start] = {{json{{"plan_id", "p"}, {"run_id", "r"}}, 202}};
  controller.answers[status] = {{json{{"state", "issuing"}}}, {json{{"state", "completed"}}}};
  result = wait();
  Expect(result.completed && controller.requests.back().second ==
                                 json{{"plan_id", "p"}, {"run_id", "r"}},
         "wrong deletion of a training model");
}

}  // namespace

int client_steps_tests() {
  TestMergePatch();
  TestPlaneEditor();
  TestModelDeletion();
  return 0;
}
