#include <chrono>
#include <deque>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/office/plane_office_call_turn.h"
#include "naim/control/office/plane_office_service.h"
#include "naim/control/office/plane_office_stream.h"
#include "naim/control/office/plane_office_turn.h"
#include "naim/http/scoped_interaction_client_cancellation.h"

namespace {

using naim::controller::PlaneOfficeService;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void UpstreamPaths() {
  Expect(PlaneOfficeService::BuildUpstreamPath("", {}) == "/v1/office",
         "an empty suffix must read the office state");
  Expect(PlaneOfficeService::BuildUpstreamPath("/", {}) == "/v1/office",
         "a slash suffix must read the office state");
  Expect(PlaneOfficeService::BuildUpstreamPath("/goals/12/answer", {}) ==
             "/v1/office/goals/12/answer",
         "the suffix must follow /v1/office");
  Expect(PlaneOfficeService::BuildUpstreamPath(
             "/events", {{"after", "41"}, {"wait_ms", "20000"}, {"limit", "50"}}) ==
             "/v1/office/events?after=41&limit=50&wait_ms=20000",
         "the office query parameters must go to the office");
  Expect(PlaneOfficeService::BuildUpstreamPath(
             "/events", {{"after", "41"}, {"wait_ms", "20000"}}, false) ==
             "/v1/office/events?after=41",
         "a request through hostd must not hold the event stream");
  for (const auto& suffix : {"goals", "/goals/../../health", "//goals", "/goals?x=1",
                             "/goals%2F1"}) {
    Expect(!PlaneOfficeService::BuildUpstreamPath(suffix, {}).has_value(),
           std::string("an unsafe suffix must be refused: ") + suffix);
  }
  Expect(!PlaneOfficeService::BuildUpstreamPath("/events", {{"token", "x"}}).has_value(),
         "an unknown query parameter must be refused");
  Expect(!PlaneOfficeService::BuildUpstreamPath("/actions", {{"state", "a&b=c"}}).has_value(),
         "a query value with separators must be refused");
}

void ApprovalDeciders() {
  Expect(PlaneOfficeService::IsApprovalDecision("POST", "/approvals/approval-4") &&
             PlaneOfficeService::IsApprovalDecision("POST", "/approvals/approval-4/"),
         "a decision path must be an approval decision, also with a slash at the end");
  for (const auto& [method, path] : std::vector<std::pair<std::string, std::string>>{
           {"GET", "/approvals/approval-4"},
           {"POST", "/approvals/"},
           {"POST", "/approvals/a/b"},
           {"POST", "/goals/goal-1/answer"}}) {
    Expect(!PlaneOfficeService::IsApprovalDecision(method, path),
           "an other request is not an approval decision: " + method + " " + path);
  }
  naim::UserRecord user;
  naim::AuthSessionRecord session;
  session.session_kind = "service";
  session.principal_id = "sa-1";
  Expect(PlaneOfficeService::DeciderOf(user, session) == "service:sa-1",
         "a service account must decide as service:<id>");
  session.principal_id = std::string(300, 'p');
  Expect(PlaneOfficeService::DeciderOf(user, session).size() == 128,
         "a long decider must fit the office record");
  session = {};
  session.session_kind = "web";
  user.id = 7;
  Expect(PlaneOfficeService::DeciderOf(user, session) == "user:7",
         "a stored user must decide as user:<id>");
  session.session_kind = "secured_ssh";
  Expect(PlaneOfficeService::DeciderOf(user, session).empty(),
         "a secured SSH session has no named principal");
}

void ProxyErrors() {
  const auto db_path =
      (std::filesystem::temp_directory_path() / "naim-plane-office-service-tests.sqlite").string();
  std::filesystem::remove(db_path);
  HttpRequest request;
  request.method = "DELETE";
  auto response = PlaneOfficeService().Proxy(db_path, "alpha", request, "/goals/1");
  Expect(response.status_code == 405, "the office proxy must accept only GET and POST");
  request.method = "GET";
  response = PlaneOfficeService().Proxy(db_path, "alpha", request, "/../health");
  Expect(response.status_code == 400, "the office proxy must refuse an unsafe path");
  response = PlaneOfficeService().Proxy(db_path, "alpha", request, "");
  Expect(response.status_code == 404 &&
             nlohmann::json::parse(response.body).at("error").at("code") == "plane_not_found",
         "the office proxy must report an unknown plane");
  std::filesystem::remove(db_path);
}

// An office that answers from a script and records the requests that reach
// it. An answer with status 0 is a transport failure. As in the controller
// transport, a request does not reach the office after the client of the
// thread left.
class ScriptedOffice final : public naim::controller::OfficeTransport {
 public:
  void Answer(int status, const nlohmann::json& body) {
    HttpResponse response;
    response.status_code = status;
    response.body = body.dump();
    answers_.push_back(response);
  }
  HttpResponse Send(const std::string& method,
                    const std::string& suffix,
                    const std::map<std::string, std::string>& query,
                    const std::string& body) override {
    ScopedInteractionClientCancellation::Check();
    calls.push_back(method + " " + suffix + (query.contains("wait_ms") ? "?wait" : "") +
                    (body.empty() || body == "{}" ? "" : " " + body));
    if (answers_.empty()) {
      HttpResponse response;
      response.status_code = 200;
      response.body = R"({"state":"ready"})";
      return response;
    }
    auto response = answers_.front();
    answers_.pop_front();
    if (response.status_code == 0) {
      throw std::runtime_error("connection refused");
    }
    return response;
  }
  std::vector<std::string> calls;

 private:
  std::deque<HttpResponse> answers_;
};

// A transport that a call turn owns and that sends to a scripted office.
class ForwardingOffice final : public naim::controller::OfficeTransport {
 public:
  explicit ForwardingOffice(ScriptedOffice& office) : office_(office) {}
  HttpResponse Send(const std::string& method,
                    const std::string& suffix,
                    const std::map<std::string, std::string>& query,
                    const std::string& body) override {
    return office_.Send(method, suffix, query, body);
  }

 private:
  ScriptedOffice& office_;
};

void OfficeCallTurns() {
  using naim::controller::OfficeTurnError;
  using naim::controller::PlaneOfficeCallTurn;
  ScriptedOffice* office = nullptr;
  int transports = 0;
  const auto factory = [&]() -> std::unique_ptr<naim::controller::OfficeTransport> {
    ++transports;
    auto made = std::make_unique<ScriptedOffice>();
    office = made.get();
    office->Answer(201, {{"id", "task-1"}, {"state", "ready"}});
    office->Answer(200, {{"id", "task-1"}, {"state", "leased"}, {"lease_id", "lease-1"}});
    return made;
  };
  const auto take = [&](const std::map<std::string, std::string>& headers,
                        const std::string& owner_kind) {
    return PlaneOfficeCallTurn::Take(headers, owner_kind, "request-1", "interaction",
                                     std::chrono::seconds(5), factory);
  };
  Expect(take({}, "service_account:sentinel") == nullptr && transports == 0,
         "a call without an office role must not ask the office");
  for (const auto& [headers, owner_kind] :
       std::vector<std::pair<std::map<std::string, std::string>, std::string>>{
           {{{"x-naim-office-role", "analysis"}}, "user:1"},
           {{{"x-naim-office-role", "Bad Role"}}, "service_account:sentinel"}}) {
    bool refused = false;
    try {
      (void)take(headers, owner_kind);
    } catch (const OfficeTurnError& error) {
      refused = error.status() == 400 && error.code() == "invalid_office_role";
    }
    Expect(refused && transports == 0,
           "a user session or a bad role name must not take a turn: " + owner_kind);
  }
  {
    auto turn = take({{"x-naim-office-role", "analysis"}, {"x-naim-office-task", "sentinel\n.x"}},
                     "external_subject:sentinel:abc");
    Expect(turn && turn->active() && transports == 1 &&
               office->calls.front() ==
                   R"(POST /tasks {"origin":"interaction","role":"analysis","title":"sentinel.x"})",
           "a service call must take a turn with the clean task title");
    turn->Finish(true, "done");
  }
  auto untitled = take({{"x-naim-office-role", "dialogue"}}, "service_account:sentinel");
  Expect(office->calls.front() ==
             R"(POST /tasks {"origin":"interaction","role":"dialogue","title":"request-1"})",
         "a turn without a task title must use the request ID");
  // The call fails after the client left: the turn still ends on the office.
  ScriptedOffice kept;
  kept.Answer(201, {{"id", "task-2"}, {"state", "ready"}});
  kept.Answer(200, {{"id", "task-2"}, {"state", "leased"}, {"lease_id", "lease-2"}});
  bool client_left = false;
  const std::function<bool()> stopped = [&] { return client_left; };
  try {
    const ScopedInteractionClientCancellation cancellation(stopped);
    auto turn = PlaneOfficeCallTurn::Take(
        {{"x-naim-office-role", "analysis"}}, "service_account:sentinel", "request-2",
        "interaction", std::chrono::seconds(5),
        [&] { return std::make_unique<ForwardingOffice>(kept); });
    client_left = true;
    throw std::runtime_error("the stream failed");
  } catch (const std::runtime_error&) {
  }
  Expect(kept.calls.size() == 3 && kept.calls[2] == "POST /tasks/task-2/cancel",
         "a call that fails after the client left must cancel its turn");
}

void OfficeTurns() {
  using naim::controller::OfficeTurnError;
  using naim::controller::OfficeTurnRequest;
  using naim::controller::PlaneOfficeTurn;
  const OfficeTurnRequest request{"analysis", "sampleapp.event", "managed"};
  {
    ScriptedOffice office;
    office.Answer(404, {{"status", "error"}, {"error", {{"code", "office_disabled"}}}});
    PlaneOfficeTurn turn(office, request, std::chrono::seconds(5));
    Expect(!turn.active() && office.calls.size() == 1,
           "a plane without an office must give an inactive turn");
    turn.Finish(true, "done");
    Expect(office.calls.size() == 1, "an inactive turn must not call the office");
  }
  {
    ScriptedOffice office;
    office.Answer(400, {{"error", "invalid_request"}, {"message", "role"}});
    bool refused = false;
    try {
      PlaneOfficeTurn turn(office, request, std::chrono::seconds(5));
    } catch (const OfficeTurnError& error) {
      refused = error.status() == 409 && error.code() == "office_role_unknown" &&
                !error.retryable();
    }
    Expect(refused, "an unknown role must be refused");
  }
  {
    ScriptedOffice office;
    office.Answer(201, {{"id", "task-7"}, {"state", "ready"}});
    office.Answer(200, {{"id", "task-7"}, {"state", "leased"}, {"lease_id", "lease-1"}});
    {
      PlaneOfficeTurn turn(office, request, std::chrono::seconds(5));
      Expect(turn.active() && turn.task_id() == "task-7", "the turn must keep its task");
      turn.Finish(false, "model\ncall failed");
    }
    Expect(office.calls.size() == 3 &&
               office.calls[0] ==
                   R"(POST /tasks {"origin":"managed","role":"analysis","title":"sampleapp.event"})" &&
               office.calls[1] == "GET /tasks/task-7?wait" &&
               office.calls[2] ==
                   R"(POST /tasks/task-7/finish {"lease_id":"lease-1","ok":false,"reason":"modelcall failed"})",
           "the turn must create, wait for and finish its task");
  }
  {
    ScriptedOffice office;
    office.Answer(201, {{"id", "task-8"}, {"state", "ready"}});
    office.Answer(200, {{"id", "task-8"}, {"state", "leased"}, {"lease_id", "lease-2"}});
    { PlaneOfficeTurn turn(office, request, std::chrono::seconds(5)); }
    Expect(office.calls.size() == 3 && office.calls[2] == "POST /tasks/task-8/cancel",
           "a turn that is not finished must be cancelled");
  }
  {
    // A failed end request is sent again.
    ScriptedOffice office;
    office.Answer(201, {{"id", "task-11"}, {"state", "ready"}});
    office.Answer(200, {{"id", "task-11"}, {"state", "leased"}, {"lease_id", "lease-3"}});
    office.Answer(503, {{"status", "error"}, {"error", {{"code", "office_unavailable"}}}});
    office.Answer(0, nlohmann::json::object());
    office.Answer(200, {{"id", "task-11"}, {"state", "done"}});
    PlaneOfficeTurn turn(office, request, std::chrono::seconds(5));
    turn.Finish(true, "done");
    const std::string finish =
        R"(POST /tasks/task-11/finish {"lease_id":"lease-3","ok":true,"reason":"done"})";
    Expect(office.calls.size() == 5 && office.calls[2] == finish && office.calls[3] == finish &&
               office.calls[4] == finish,
           "a failed finish must be sent again");
  }
  {
    // The number of end requests has a limit, and a refusal is not sent again.
    ScriptedOffice office;
    office.Answer(201, {{"id", "task-12"}, {"state", "ready"}});
    office.Answer(200, {{"id", "task-12"}, {"state", "leased"}, {"lease_id", "lease-4"}});
    for (int i = 0; i < 4; ++i) {
      office.Answer(503, {{"status", "error"}, {"error", {{"code", "office_unavailable"}}}});
    }
    { PlaneOfficeTurn turn(office, request, std::chrono::seconds(5)); }
    Expect(office.calls.size() == 2 + PlaneOfficeTurn::kReleaseAttempts &&
               office.calls.back() == "POST /tasks/task-12/cancel",
           "a failed cancel must be sent again up to the limit");

    ScriptedOffice refusing;
    refusing.Answer(201, {{"id", "task-13"}, {"state", "ready"}});
    refusing.Answer(200, {{"id", "task-13"}, {"state", "leased"}, {"lease_id", "lease-5"}});
    refusing.Answer(409, {{"error", "lease_lost"}});
    PlaneOfficeTurn turn(refusing, request, std::chrono::seconds(5));
    turn.Finish(false, "failed");
    Expect(refusing.calls.size() == 3, "a refused finish must not be sent again");
  }
  {
    // The stream closes the client connection before the turn ends.
    ScriptedOffice office;
    office.Answer(201, {{"id", "task-14"}, {"state", "ready"}});
    office.Answer(200, {{"id", "task-14"}, {"state", "leased"}, {"lease_id", "lease-6"}});
    bool client_left = false;
    const std::function<bool()> stopped = [&] { return client_left; };
    const ScopedInteractionClientCancellation cancellation(stopped);
    {
      PlaneOfficeTurn turn(office, request, std::chrono::seconds(5));
      client_left = true;
      turn.Finish(true, "stream ended");
    }
    Expect(office.calls.size() == 3 &&
               office.calls[2] ==
                   R"(POST /tasks/task-14/finish {"lease_id":"lease-6","ok":true,"reason":"stream ended"})",
           "a turn must finish after the client left");
    client_left = false;
    office.Answer(201, {{"id", "task-15"}, {"state", "ready"}});
    office.Answer(200, {{"id", "task-15"}, {"state", "leased"}, {"lease_id", "lease-7"}});
    {
      PlaneOfficeTurn turn(office, request, std::chrono::seconds(5));
      client_left = true;
    }
    Expect(office.calls.size() == 6 && office.calls[5] == "POST /tasks/task-15/cancel",
           "a leased turn must be cancelled when it ends after the client left");
  }
  {
    ScriptedOffice office;
    office.Answer(201, {{"id", "task-9"}, {"state", "ready"}});
    bool timed_out = false;
    try {
      PlaneOfficeTurn turn(office, request, std::chrono::milliseconds(50));
    } catch (const OfficeTurnError& error) {
      timed_out = error.code() == "office_turn_timeout" && error.retryable();
    }
    Expect(timed_out && office.calls.back() == "POST /tasks/task-9/cancel",
           "a turn without an agent must end at the limit and be cancelled");
  }
  {
    ScriptedOffice office;
    office.Answer(201, {{"id", "task-10"}, {"state", "ready"}});
    office.Answer(200, {{"id", "task-10"}, {"state", "cancelled"}});
    bool ended = false;
    try {
      PlaneOfficeTurn turn(office, request, std::chrono::seconds(5));
    } catch (const OfficeTurnError& error) {
      ended = error.code() == "office_turn_ended";
    }
    Expect(ended, "a turn that the office ended must be reported");
  }
  {
    ScriptedOffice office;
    office.Answer(503, {{"status", "error"}, {"error", {{"code", "office_unavailable"}}}});
    bool unavailable = false;
    try {
      PlaneOfficeTurn turn(office, request, std::chrono::seconds(5));
    } catch (const OfficeTurnError& error) {
      unavailable = error.status() == 503 && error.code() == "office_unavailable";
    }
    Expect(unavailable, "an office that does not answer must give a retryable error");
  }
  Expect(PlaneOfficeTurn::NormalizeRole("analysis") == "analysis" &&
             PlaneOfficeTurn::NormalizeRole("Bad Role").empty() &&
             PlaneOfficeTurn::NormalizeRole("").empty(),
         "office role names must be checked");
}

// A stream client that records the frames and leaves after `waits` waits.
class RecordingSink final : public naim::controller::OfficeStreamSink {
 public:
  explicit RecordingSink(int waits) : waits_(waits) {}
  bool Event(std::int64_t id, const std::string& name, const std::string& data) override {
    frames.push_back(std::to_string(id) + " " + name + " " + data);
    return true;
  }
  bool Comment(const std::string& text) override {
    frames.push_back(":" + text);
    return true;
  }
  bool Wait(std::chrono::milliseconds time) override {
    pauses.push_back(time);
    return --waits_ > 0;
  }
  std::vector<std::string> frames;
  std::vector<std::chrono::milliseconds> pauses;

 private:
  int waits_;
};

void OfficeStreams() {
  using naim::controller::PlaneOfficeStream;
  HttpRequest request;
  request.method = "GET";
  request.path = "/api/v1/planes/sampleapp-demo/office/stream";
  Expect(PlaneOfficeStream::PlaneName(request) == std::optional<std::string>("sampleapp-demo"),
         "the stream must find its plane");
  for (const auto* path : {"/api/v1/planes//office/stream", "/api/v1/planes/a/b/office/stream",
                           "/api/v1/planes/sampleapp-demo/office", "/api/v1/planes/office/stream"}) {
    request.path = path;
    Expect(!PlaneOfficeStream::PlaneName(request).has_value(),
           std::string("an other path is not an office stream: ") + path);
  }
  request.path = "/api/v1/planes/sampleapp-demo/office/stream";
  request.method = "POST";
  Expect(!PlaneOfficeStream::PlaneName(request).has_value(), "the stream is only GET");

  request.method = "GET";
  Expect(PlaneOfficeStream::StartAfter(request) == std::optional<std::int64_t>(0),
         "a new client starts at the first event");
  request.headers["last-event-id"] = "41";
  Expect(PlaneOfficeStream::StartAfter(request) == std::optional<std::int64_t>(41),
         "a client continues after Last-Event-ID");
  request.query_params["after"] = "7";
  Expect(PlaneOfficeStream::StartAfter(request) == std::optional<std::int64_t>(7),
         "the after parameter comes before Last-Event-ID");
  request.query_params["after"] = "-1";
  Expect(!PlaneOfficeStream::StartAfter(request).has_value(), "after must be a whole number");

  {
    ScriptedOffice office;
    office.Answer(200, {{"agents", nlohmann::json::array()}});
    office.Answer(200, {{"events",
                         {{{"seq", 5}, {"kind", "task"}},
                          {{"seq", 3}, {"kind", "old"}},
                          {{"seq", 6}, {"kind", "bad\nkind"}}}},
                        {"last_seq", 6}});
    office.Answer(200, {{"agents", {"a"}}});
    office.Answer(200, {{"events", nlohmann::json::array()}, {"last_seq", 6}});
    RecordingSink sink(2);
    PlaneOfficeStream().Run(office, sink, 4);
    Expect(sink.frames.size() == 4 &&
               sink.frames[0] == R"(4 office.state {"agents":[]})" &&
               sink.frames[1] == R"(5 office.task {"kind":"task","seq":5})" &&
               sink.frames[2] == "6 office.badkind {\"kind\":\"bad\\nkind\",\"seq\":6}" &&
               sink.frames[3] == R"(6 office.state {"agents":["a"]})",
           "the stream must send the state, the new events and the state again");
    Expect(office.calls.size() == 4 && office.calls[0] == "GET " &&
               office.calls[1] == "GET /events?wait" && office.calls[3] == "GET /events?wait",
           "the stream must only read the office");
    Expect(sink.pauses.size() == 2 && sink.pauses[0] == std::chrono::seconds(1),
           "the stream must wait when the office answers at once");
  }
  {
    ScriptedOffice office;
    office.Answer(200, {{"agents", nlohmann::json::array()}});
    office.Answer(200, {{"events", {{{"seq", 30}, {"kind", "task"}}}},
                        {"last_seq", 30},
                        {"gap", true},
                        {"oldest_seq", 30}});
    office.Answer(200, {{"agents", {"b"}}});
    office.Answer(200, {{"events", nlohmann::json::array()}, {"last_seq", 30}});
    RecordingSink sink(2);
    PlaneOfficeStream().Run(office, sink, 4);
    Expect(sink.frames.size() == 4 &&
               sink.frames[1] == R"(4 office.gap {"after":4,"oldest_seq":30})" &&
               sink.frames[2] == R"(30 office.task {"kind":"task","seq":30})" &&
               sink.frames[3] == R"(30 office.state {"agents":["b"]})",
           "a lost range of events must send a gap and then the state");
  }
  {
    ScriptedOffice office;
    office.Answer(404, {{"status", "error"}, {"error", {{"code", "office_disabled"}}}});
    RecordingSink sink(5);
    PlaneOfficeStream().Run(office, sink, 0);
    Expect(sink.frames.size() == 1 &&
               sink.frames[0] == R"(0 office.error {"error":"office_disabled","status":404})",
           "a plane without an office must end the stream with an error frame");
  }
  {
    ScriptedOffice office;
    office.Answer(200, nlohmann::json::object());
    office.Answer(503, {{"error", "busy"}});
    RecordingSink sink(5);
    PlaneOfficeStream().Run(office, sink, 9);
    Expect(sink.frames.size() == 2 &&
               sink.frames[1] == R"(9 office.error {"error":"busy","status":503})",
           "an office failure must end the stream with an error frame");
  }
}

}  // namespace

int plane_office_service_tests() {
  UpstreamPaths();
  ApprovalDeciders();
  ProxyErrors();
  OfficeTurns();
  OfficeCallTurns();
  OfficeStreams();
  std::cout << "Plane office service: upstream paths, proxy errors, office turns and streams "
               "passed\n";
  return 0;
}
