#include <httplib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "naim/controller/app/controller_command_line.h"
#include "naim/controller/app/remote_controller_cli_service.h"

namespace {

using naim::controller::ControllerCommandLine;
using naim::controller::RemoteControllerCliService;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("remote_controller_cli_service_tests: " + message);
  }
}

// What a command did: its exit code, its two outputs and its request, for
// example "POST /api/v1/planes/a/start?x=1".
struct Result {
  int exit_code = 0;
  std::string output;
  std::string errors;
  std::string request;
};

// Keeps the text that a command writes to a standard stream.
class Capture final {
 public:
  explicit Capture(std::ostream& stream) : stream_(stream), before_(stream.rdbuf(text_.rdbuf())) {}
  ~Capture() { stream_.rdbuf(before_); }
  Capture(const Capture&) = delete;
  Capture& operator=(const Capture&) = delete;

  std::string Text() const { return text_.str(); }

 private:
  std::ostringstream text_;
  std::ostream& stream_;
  std::streambuf* before_;
};

// Sets a variable of the environment and restores it.
class Variable final {
 public:
  Variable(std::string name, const std::string& value) : name_(std::move(name)) {
    if (const char* before = std::getenv(name_.c_str()); before != nullptr) {
      before_ = before;
    }
    setenv(name_.c_str(), value.c_str(), 1);
  }
  ~Variable() {
    if (before_) {
      setenv(name_.c_str(), before_->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }
  Variable(const Variable&) = delete;
  Variable& operator=(const Variable&) = delete;

 private:
  std::string name_;
  std::optional<std::string> before_;
};

// A folder for the files of a test.
class Folder final {
 public:
  Folder() {
    std::filesystem::remove_all(path);
    std::filesystem::create_directories(path / "naim");
  }
  ~Folder() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
  Folder(const Folder&) = delete;
  Folder& operator=(const Folder&) = delete;

  const std::filesystem::path path =
      std::filesystem::temp_directory_path() / ("naim-remote-" + std::to_string(getpid()));
};

class Controller final {
 public:
  Controller() {
    // Before the body, because a request can have no body and no length.
    server_.set_pre_routing_handler([this](const auto& request, auto& response) {
      if (request.get_header_value_u64("Content-Length") > 0) {
        return httplib::Server::HandlerResponse::Unhandled;
      }
      Answer(request, response);
      return httplib::Server::HandlerResponse::Handled;
    });
    server_.Post(".*", [this](const auto& request, auto& response) { Answer(request, response); });
    server_.set_keep_alive_max_count(1);
    port_ = server_.bind_to_any_port("127.0.0.1");
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }
  ~Controller() {
    server_.stop();
    thread_.join();
  }

  // As the program: an exception gives the text "error: ..." and the code 1.
  Result Run(const std::vector<std::string>& arguments) {
    std::vector<std::string> all{"naim-controller"};
    all.insert(all.end(), arguments.begin(), arguments.end());
    std::vector<char*> values;
    for (auto& argument : all) {
      values.push_back(argument.data());
    }
    const ControllerCommandLine cli(static_cast<int>(values.size()), values.data());
    request_.clear();
    Result result;
    const Capture output(std::cout);
    const Capture errors(std::cerr);
    try {
      result.exit_code = RemoteControllerCliService("127.0.0.1:" + std::to_string(port_))
                             .ExecuteCommand(arguments.front(), cli);
    } catch (const std::exception& error) {
      std::cerr << "error: " << error.what() << "\n";
      result.exit_code = 1;
    }
    result.output = output.Text();
    result.errors = errors.Text();
    const std::lock_guard lock(mutex_);
    result.request = request_;
    return result;
  }
  std::string Header(const std::string& name) {
    const std::lock_guard lock(mutex_);
    const auto header = headers_.find(name);
    return header == headers_.end() ? "" : header->second;
  }

  // Set them only between two commands.
  int status = 200;
  std::string answer = "{}";

 private:
  void Answer(const httplib::Request& request, httplib::Response& response) {
    const std::lock_guard lock(mutex_);
    request_ = request.method + " " + request.target;
    if (!request.body.empty()) {
      request_ += " " + request.body;
    }
    headers_ = request.headers;
    response.status = status;
    response.set_content(answer, "application/json");
  }

  httplib::Server server_;
  std::mutex mutex_;
  std::string request_;
  httplib::Headers headers_;
  int port_ = 0;
  std::thread thread_;
};

struct Case {
  std::vector<std::string> arguments;
  std::string request;
};

// The request of each command, with all its options and with only the
// necessary ones.
const std::vector<Case>& Cases() {
  static const std::vector<Case> cases{
      {{"list-planes"}, "GET /api/v1/planes"},
      {{"show-plane", "--plane", "a"}, "GET /api/v1/planes/a"},
      {{"start-plane", "--plane", "a"}, "POST /api/v1/planes/a/start"},
      {{"stop-plane", "--plane", "a"}, "POST /api/v1/planes/a/stop"},
      {{"delete-plane", "--plane", "a"}, "DELETE /api/v1/planes/a"},
      {{"show-state"}, "GET /api/v1/state"},
      {{"show-hostd-hosts"}, "GET /api/v1/hostd/hosts?node="},
      {{"show-hostd-hosts", "--node", "n"}, "GET /api/v1/hostd/hosts?node=n"},
      {{"revoke-hostd", "--node", "n", "--message", "m"},
       R"(POST /api/v1/hostd/hosts/n/revoke {"message":"m"})"},
      {{"rotate-hostd-key", "--node", "n", "--public-key", "key"},
       R"(POST /api/v1/hostd/hosts/n/rotate-key {"public_key_base64":"key"})"},
      {{"reset-hostd-onboarding", "--node", "n"},
       "POST /api/v1/hostd/hosts/n/reset-onboarding"},
      {{"set-hostd-storage-role", "--node", "n", "--status", "enabled"},
       R"(POST /api/v1/hostd/hosts/n/storage-role {"enabled":true})"},
      {{"set-hostd-storage-role", "--node", "n", "--status", "disabled", "--message", "m"},
       R"(POST /api/v1/hostd/hosts/n/storage-role {"enabled":false,"message":"m"})"},
      {{"show-host-assignments", "--node", "n"}, "GET /api/v1/host-assignments?node=n"},
      {{"show-host-observations"}, "GET /api/v1/host-observations?plane=&node=&stale_after="},
      {{"show-host-observations", "--plane", "p", "--node", "n", "--stale-after", "5"},
       "GET /api/v1/host-observations?plane=p&node=n&stale_after=5"},
      {{"show-host-health", "--node", "n", "--stale-after", "5"},
       "GET /api/v1/host-health?node=n&stale_after=5"},
      {{"show-telemetry-health", "--plane", "p"}, "GET /api/v1/telemetry/health?plane=p"},
      {{"show-disk-state", "--plane", "p", "--node", "n"},
       "GET /api/v1/disk-state?node=n&plane=p"},
      {{"show-rollout-actions", "--plane", "p", "--node", "n"},
       "GET /api/v1/rollout-actions?node=n&plane=p"},
      {{"show-rebalance-plan", "--plane", "p", "--node", "n", "--stale-after", "5"},
       "GET /api/v1/rebalance-plan?node=n&plane=p&stale_after=5"},
      {{"show-events", "--plane", "p", "--node", "n", "--worker", "w", "--category", "c",
        "--limit", "3"},
       "GET /api/v1/events?plane=p&node=n&worker=w&category=c&limit=3"},
      {{"show-events"}, "GET /api/v1/events?plane=&node=&worker=&category=&limit="},
      {{"show-node-availability"}, "GET /api/v1/node-availability?node="},
      {{"validate-bundle", "--bundle", "b"}, "POST /api/v1/bundles/validate?bundle=b"},
      {{"preview-bundle", "--bundle", "b", "--node", "n"},
       "POST /api/v1/bundles/preview?bundle=b&node=n"},
      {{"import-bundle", "--bundle", "b"}, "POST /api/v1/bundles/import?bundle=b"},
      {{"apply-bundle", "--bundle", "b", "--artifacts-root", "r"},
       "POST /api/v1/bundles/apply?bundle=b&artifacts_root=r"},
      {{"scheduler-tick"}, "POST /api/v1/scheduler-tick?artifacts_root="},
      {{"reconcile-rebalance-proposals"},
       "POST /api/v1/reconcile-rebalance-proposals?artifacts_root="},
      {{"reconcile-rollout-actions", "--artifacts-root", "r"},
       "POST /api/v1/reconcile-rollout-actions?artifacts_root=r"},
      {{"apply-rebalance-proposal", "--worker", "w"},
       "POST /api/v1/apply-rebalance-proposal?worker=w&artifacts_root="},
      {{"set-rollout-action-status", "--id", "7", "--status", "s", "--message", "m"},
       "POST /api/v1/set-rollout-action-status?id=7&status=s&message=m"},
      {{"enqueue-rollout-eviction", "--id", "7"}, "POST /api/v1/enqueue-rollout-eviction?id=7"},
      {{"apply-ready-rollout-action", "--id", "7", "--artifacts-root", "r"},
       "POST /api/v1/apply-ready-rollout-action?id=7&artifacts_root=r"},
      {{"set-node-availability", "--node", "n", "--availability", "active"},
       "POST /api/v1/node-availability?node=n&availability=active&message="},
      {{"retry-host-assignment", "--id", "7"}, "POST /api/v1/retry-host-assignment?id=7"},
  };
  return cases;
}

// The commands that print the field "output" and end with "exit_code".
const std::set<std::string>& Actions() {
  static const std::set<std::string> actions{
      "start-plane",     "stop-plane",
      "delete-plane",    "revoke-hostd",
      "rotate-hostd-key", "validate-bundle",
      "preview-bundle",  "import-bundle",
      "apply-bundle",    "scheduler-tick",
      "reconcile-rebalance-proposals", "reconcile-rollout-actions",
      "apply-rebalance-proposal", "set-rollout-action-status",
      "enqueue-rollout-eviction", "apply-ready-rollout-action",
      "set-node-availability", "retry-host-assignment"};
  return actions;
}

void TestCommands(Controller& controller) {
  for (const auto& test : Cases()) {
    const auto& command = test.arguments.front();
    const bool action = Actions().contains(command);
    // These commands print the HTTP status and end with 0 also after an error.
    const bool with_status = command == "list-planes" || command == "show-plane";

    controller.status = 200;
    controller.answer = R"({"exit_code":3,"output":"done","value":1})";
    const auto good = controller.Run(test.arguments);
    Expect(good.request == test.request, command + " sends " + good.request);
    Expect(good.errors.empty(), command + " writes an error: " + good.errors);
    const std::string fields = "  \"exit_code\": 3,\n  \"output\": \"done\",\n  \"value\": 1\n}\n";
    if (action) {
      Expect(good.exit_code == 3 && good.output == "done\n", command + " prints " + good.output);
    } else {
      Expect(good.exit_code == 0 &&
                 good.output == (with_status ? "{\n  \"_http_status\": 200,\n" : "{\n") + fields,
             command + " prints " + good.output);
    }

    controller.status = 409;
    controller.answer = R"({"message":"no"})";
    const auto refused = controller.Run(test.arguments);
    if (with_status) {
      Expect(refused.exit_code == 0 && refused.errors.empty() &&
                 refused.output == "{\n  \"_http_status\": 409,\n  \"message\": \"no\"\n}\n",
             command + " prints after an error: " + refused.output);
    } else {
      Expect(refused.exit_code == 1 && refused.output.empty() &&
                 refused.errors == "{\n  \"message\": \"no\"\n}\n",
             command + " writes after an error: " + refused.errors);
    }
  }
}

void TestAnswers(Controller& controller) {
  controller.status = 200;
  for (const auto& [answer, output] : std::vector<std::pair<std::string, std::string>>{
           {R"({"output":"a\nb\n"})", "a\nb\n"},
           {R"({"value":1})", "{\n  \"value\": 1\n}\n"},
           {"", "{}\n"}}) {
    controller.answer = answer;
    const auto result = controller.Run({"scheduler-tick"});
    Expect(result.exit_code == 0 && result.output == output,
           "the answer " + answer + " prints " + result.output);
  }
  controller.answer = "<html>";
  const auto result = controller.Run({"show-state"});
  Expect(result.exit_code == 1 && result.output.empty() && result.errors.starts_with("error: "),
         "an answer that is not JSON gives " + result.errors);
}

void TestMissingOptions(Controller& controller) {
  const std::vector<std::pair<std::vector<std::string>, std::string>> cases{
      {{"show-plane"}, "missing required --plane for remote show-plane"},
      {{"start-plane"}, "missing required --plane for remote start-plane"},
      {{"stop-plane"}, "missing required --plane for remote stop-plane"},
      {{"delete-plane"}, "missing required --plane for remote delete-plane"},
      {{"revoke-hostd"}, "--node is required"},
      {{"rotate-hostd-key"}, "--node is required"},
      {{"rotate-hostd-key", "--node", "n"}, "--public-key is required"},
      {{"reset-hostd-onboarding"}, "--node is required"},
      {{"set-hostd-storage-role"}, "--node is required"},
      {{"set-hostd-storage-role", "--node", "n"}, "--status is required"},
      {{"set-hostd-storage-role", "--node", "n", "--status", "on"},
       "--status must be enabled or disabled"},
      {{"validate-bundle"}, "--bundle is required"},
      {{"preview-bundle"}, "--bundle is required"},
      {{"import-bundle"}, "--bundle is required"},
      {{"apply-bundle"}, "--bundle is required"},
      {{"apply-rebalance-proposal"}, "--worker is required"},
      {{"set-rollout-action-status"}, "--id is required"},
      {{"set-rollout-action-status", "--id", "7"}, "--status is required"},
      {{"enqueue-rollout-eviction"}, "--id is required"},
      {{"apply-ready-rollout-action"}, "--id is required"},
      {{"set-node-availability"}, "--node is required"},
      {{"set-node-availability", "--node", "n"}, "--availability is required"},
      {{"retry-host-assignment"}, "--id is required"},
      {{"unknown"}, "command 'unknown' is not available through --controller yet"},
  };
  for (const auto& [arguments, text] : cases) {
    const auto result = controller.Run(arguments);
    Expect(result.exit_code == 1 && result.output.empty() && result.request.empty() &&
               result.errors == "error: " + text + "\n",
           arguments.front() + " without an option gives " + result.errors);
  }
}

void TestCredential(Controller& controller) {
  controller.status = 200;
  controller.answer = "{}";
  {
    const Variable token("NAIM_CONTROLLER_SESSION_TOKEN", "secret\r\n");
    controller.Run({"show-state"});
  }
  Expect(controller.Header("X-Naim-Session-Token") == "secret",
         "the request has no credential of the environment");
  // The options come before the credential.
  const Variable wrong("NAIM_CONTROLLER_SESSION_TOKEN", "a\nb");
  Expect(controller.Run({"show-plane"}).errors.contains("--plane"),
         "a wrong credential hides a missing option");
  const auto refused = controller.Run({"show-state"});
  Expect(refused.exit_code == 1 && refused.request.empty() &&
             refused.errors.contains("credential"),
         "the command sends a wrong credential");
}

// Values with special letters, and answers that are not an object.
void TestValues(Controller& controller) {
  controller.status = 200;
  controller.answer = "{}";
  const auto result =
      controller.Run({"revoke-hostd", "--node", "a/b", "--message", "stop now & wait=1"});
  Expect(result.request ==
             R"(POST /api/v1/hostd/hosts/a%2Fb/revoke {"message":"stop now & wait=1"})",
         "the values are not encoded: " + result.request);
  const auto events = controller.Run({"show-events", "--plane", "a b&c=1"});
  Expect(events.request == "GET /api/v1/events?plane=a%20b%26c%3D1&node=&worker=&category=&limit=",
         "the query is not encoded: " + events.request);
  Expect(controller.Run({"show-plane", "--plane", ""}).request.empty(),
         "the command sends an empty name");

  // A wrong number is an error, also if the command does not use it.
  const auto number = controller.Run({"start-plane", "--plane", "a", "--id", "b"});
  Expect(number.exit_code == 1 && number.request.empty(), "a wrong number is not an error");

  // Each option is read only once.
  const Folder folder;
  const auto pipe = folder.path / "key";
  Expect(mkfifo(pipe.c_str(), 0600) == 0, "cannot make a pipe");
  // It has no writer, so a command that reads it would wait.
  const auto missing = controller.Run({"rotate-hostd-key", "--public-key", pipe});
  Expect(missing.errors == "error: --node is required\n", "another error: " + missing.errors);
  Expect(!controller.Run({"show-state", "--public-key", pipe}).request.empty(),
         "a command does not ignore the key");
  std::promise<Result> promise;
  auto finished = promise.get_future();
  std::thread command([&] {
    promise.set_value(
        controller.Run({"rotate-hostd-key", "--node", "a", "--public-key", pipe}));
  });
  std::ofstream(pipe) << "abc\n";
  const bool once = finished.wait_for(std::chrono::seconds(20)) == std::future_status::ready;
  if (!once) {
    // Ends a second read.
    std::ofstream(pipe) << "";
  }
  command.join();
  Expect(once, "the key is read two times");
  const auto key = finished.get();
  Expect(key.request.ends_with(R"({"public_key_base64":"abc"})"), "the key is not read: " + key.request);

  controller.answer = "[1]";
  for (const auto* command : {"list-planes", "show-state", "scheduler-tick"}) {
    const auto list = controller.Run({command});
    Expect(list.exit_code == 0 && list.output == "[\n  1\n]\n" && list.errors.empty(),
           std::string(command) + " does not print a list: " + list.output + list.errors);
  }
}

std::optional<std::string> Address(std::vector<std::string> arguments) {
  arguments.insert(arguments.begin(), {"naim-controller", "show-state"});
  std::vector<char*> values;
  for (auto& argument : arguments) {
    values.push_back(argument.data());
  }
  return RemoteControllerCliService::FindAddress(
      ControllerCommandLine(static_cast<int>(values.size()), values.data()));
}

void TestAddress() {
  const Folder folder;
  const auto file = folder.path / "naim" / "controller";
  {
    const Variable config("XDG_CONFIG_HOME", folder.path.string());
    const Variable none("NAIM_CONTROLLER", "");
    Expect(!Address({}), "an address comes from nowhere");
    std::ofstream(file) << "\n";
    Expect(!Address({}), "an empty file gives an address");
    std::ofstream(file) << " http://file:1 \n";
    Expect(Address({}) == "http://file:1", "the file gives no address");
    const Variable variable("NAIM_CONTROLLER", "http://variable:1");
    Expect(Address({}) == "http://variable:1", "the variable does not come before the file");
    Expect(Address({"--controller", "http://option:1"}) == "http://option:1",
           "the option does not come first");
    Expect(!Address({"--controller", "http://option:1", "--db", "a.sqlite"}),
           "a local database has an address");
  }
  {
    const Variable none("NAIM_CONTROLLER", "");
    const Variable config("XDG_CONFIG_HOME", "");
    const Variable home("HOME", folder.path.string());
    std::filesystem::create_directory(folder.path / ".config");
    std::filesystem::rename(folder.path / "naim", folder.path / ".config" / "naim");
    Expect(Address({}) == "http://file:1", "the home folder gives no address");
  }
}

}  // namespace

int remote_controller_cli_service_tests() {
  // The credential of the computer is not for the tests.
  const Variable session("NAIM_CONTROLLER_SESSION_TOKEN", "");
  const Variable token("NAIM_CONTROLLER_TOKEN", "");
  const Variable key("NAIM_CONTROLLER_BEARER_TOKEN", "");
  const Variable cookie("NAIM_CONTROLLER_COOKIE", "");
  Controller controller;
  TestCommands(controller);
  TestAnswers(controller);
  TestMissingOptions(controller);
  TestCredential(controller);
  TestValues(controller);
  TestAddress();
  return 0;
}
