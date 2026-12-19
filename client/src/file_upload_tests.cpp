#include <httplib.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "naim/api/http/routed_request.h"
#include "naim/api/training/training_upload_http_service.h"
#include "naim/client/client.h"
#include "naim/client/client_transport_error.h"
#include "naim/client/file_upload.h"
#include "naim/client/upload_error.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_uploads.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace {

using namespace std::chrono_literals;
using naim::HttpRequest;
using naim::client::Client;
using naim::client::ClientCredentials;
using naim::client::FileUpload;
using naim::client::UploadError;
using naim::client::UploadStatus;
using naim::controller::AuthSupportService;
using nlohmann::json;
namespace fs = std::filesystem;

constexpr std::uint64_t kPart = 4 * 1024 * 1024;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("file_upload_tests: " + message);
  }
}

class Progress final : public naim::client::UploadHandler {
 public:
  using Action = std::function<bool(const UploadStatus&)>;
  explicit Progress(Action action = [](const UploadStatus&) { return true; })
      : action_(std::move(action)) {}
  bool OnProgress(const UploadStatus& status) override {
    last = status;
    return action_(status);
  }

  UploadStatus last;

 private:
  Action action_;
};

// The upload routes of the controller on 127.0.0.1, and a storage node.
class Controller final {
 public:
  Controller()
      : folder(fs::temp_directory_path() / ("naim-file-upload-" + std::to_string(getpid()))),
        db_((folder / "controller.sqlite").string()) {
    fs::remove_all(folder);
    fs::create_directories(folder);
    naim::ControllerStore store(db_);
    store.Initialize();
    const AuthSupportService auth;
    admin = auth.CreateControllerSession(store, store.CreateBootstrapAdmin("owner").id, "web");
    naim::RegisteredHostRecord host;
    host.node_name = "store01";
    host.registration_state = "registered";
    host.session_state = "connected";
    host.storage_role_enabled = true;
    host.capabilities_json =
        R"({"storage_root":"/storage","runtime_capabilities":{"training_upload":1}})";
    store.UpsertRegisteredHost(host);

    server_.Get(".*", [this](const auto& request, auto& response) { Answer(request, response); });
    server_.Post(".*", [this](const auto& request, auto& response) { Answer(request, response); });
    port_ = server_.bind_to_any_port("127.0.0.1");
    listener_ = std::thread([this] { server_.listen_after_bind(); });
    storage_ = std::thread([this] { RunStorage(); });
    server_.wait_until_ready();
  }
  ~Controller() {
    stop_ = true;
    server_.stop();
    listener_.join();
    storage_.join();
    std::error_code error;
    fs::remove_all(folder, error);
  }

  Client Connect(const std::string& session) const {
    return Client("http://127.0.0.1:" + std::to_string(port_),
                  ClientCredentials::SessionToken(session));
  }
  UploadStatus Upload(const fs::path& file, Progress& progress, const std::string& id = {}) const {
    const auto client = Connect(admin);
    return FileUpload(client, progress,
                      {.file = file, .node_name = "store01", .upload_id = id}, 2ms)
        .Run();
  }
  // Gives the text of the error.
  std::string Refused(const fs::path& file, Progress& progress, const std::string& id = {}) const {
    try {
      Upload(file, progress, id);
    } catch (const std::exception& error) {
      return error.what();
    }
    throw std::runtime_error("file_upload_tests: a wrong upload is complete");
  }
  std::string StateOf(const std::string& id) const {
    return Connect(admin)
        .Call({.operation = "training.uploads.read", .arguments = {{"id", id}}})
        .Json()
        .at("upload")
        .at("status");
  }
  std::string Saved(const std::string& id) {
    const std::lock_guard lock(mutex_);
    return saved_[id];
  }
  fs::path AddFile(const std::string& name, const std::string& content) const {
    const auto path = folder / name;
    std::ofstream(path, std::ios::binary) << content;
    return path;
  }

  const fs::path folder;
  std::string admin;
  // The number of parts that the controller got.
  std::atomic<int> parts = 0;
  // The controller answers the next part with HTTP 503.
  std::atomic<bool> refuse_part = false;
  // The storage node reports an error for the next part.
  std::atomic<bool> fail_storage = false;
  // The controller continues the upload, but its answer is lost.
  std::atomic<bool> lose_resume = false;
  // The controller answers the next command "pause" with HTTP 503.
  std::atomic<bool> refuse_pause = false;

 private:
  void Answer(const httplib::Request& request, httplib::Response& response) {
    const bool part = request.path.ends_with("/chunk");
    parts += part ? 1 : 0;
    if ((part && refuse_part.exchange(false)) ||
        (request.path.ends_with("/pause") && refuse_pause.exchange(false))) {
      response.status = 503;
      response.set_content(R"({"message":"not now"})", "application/json");
      return;
    }
    HttpRequest native;
    native.method = request.method;
    native.path = request.path;
    native.body = request.body;
    native.headers = {{"x-naim-session-token", request.get_header_value("X-Naim-Session-Token")}};
    const auto answer = naim::controller::TrainingUploadHttpService().TryHandle(
        db_, naim::controller::RoutedRequest(native));
    response.status = answer ? answer->status_code : 404;
    response.set_content(answer ? answer->body : "{}", "application/json");
    if (request.path.ends_with("/resume") && lose_resume.exchange(false)) {
      response.status = 502;
      response.set_content("<html>", "text/html");
    }
  }

  json Exchange(naim::ControllerStore& store, const json& body) const {
    return naim::controller::TrainingUploads(store, db_).Exchange("store01", body);
  }

  void RunStorage() {
    naim::ControllerStore store(db_);
    while (!stop_) {
      if (const auto assignment = store.ClaimNextHostAssignment("store01")) {
        try {
          Receive(store, *assignment);
        } catch (const std::exception&) {
          // The controller refused the file. It pauses the upload after the end
          // of the assignment.
        }
        store.TransitionClaimedHostAssignment(assignment->id,
                                              naim::HostAssignmentStatus::Applied, "end");
      }
      std::this_thread::sleep_for(2ms);
    }
  }

  void Receive(naim::ControllerStore& store, const naim::HostAssignment& assignment) {
    const std::string id = json::parse(assignment.desired_state_json).at("upload_id");
    const json base{{"upload_id", id}, {"assignment_id", assignment.id}};
    auto body = base;
    while (!stop_) {
      const auto answer = Exchange(store, body);
      const std::string state = answer.at("state");
      body = base;
      if (state == "chunk" && fail_storage.exchange(false)) {
        body.update({{"state", "failed"}, {"error", "the disk is full"}});
      } else if (state == "chunk") {
        const auto bytes = naim::DecodeBytesBase64(answer.at("data_base64"));
        const std::lock_guard lock(mutex_);
        auto& content = saved_[id];
        content.resize(answer.at("committed_offset").get<std::size_t>());
        content.append(bytes.begin(), bytes.end());
        body.update({{"offset", content.size()}, {"chunk_sha256", answer.at("sha256")}});
      } else if (state == "finish") {
        const auto content = Saved(id);
        body.update({{"offset", content.size()},
                     {"state", "completed"},
                     {"sha256", naim::ComputeSha256Hex(content)}});
      } else if (state == "pending") {
        std::this_thread::sleep_for(2ms);
      } else {
        return;
      }
    }
  }

  std::string db_;
  httplib::Server server_;
  int port_ = 0;
  std::atomic<bool> stop_ = false;
  std::mutex mutex_;
  std::map<std::string, std::string> saved_;
  std::thread listener_;
  std::thread storage_;
};

// A file of two complete parts and a short one.
std::string Content(const char letter) {
  std::string content(2 * kPart + 1234, letter);
  for (std::size_t index = 0; index < content.size(); index += 101) {
    content[index] = static_cast<char>(index % 251);
  }
  return content;
}

void ExpectSaved(Controller& controller, const UploadStatus& status, const std::string& content) {
  Expect(status.state == "completed" && status.confirmed_bytes == content.size() &&
             status.sha256 == naim::ComputeSha256Hex(content),
         "the upload is not complete: " + status.state);
  Expect(controller.Saved(status.id) == content, "the storage node has another file");
}

void TestUpload(Controller& controller) {
  const auto content = Content('a');
  const auto file = controller.AddFile("my \xD0\xB4\xD0\xB0\xD0\xBD\xD1\x96.jsonl", content);
  std::vector<std::uint64_t> confirmed;
  Progress progress([&](const UploadStatus& status) {
    if (confirmed.empty() || confirmed.back() != status.confirmed_bytes) {
      confirmed.push_back(status.confirmed_bytes);
    }
    return true;
  });
  controller.parts = 0;
  const auto status = controller.Upload(file, progress);
  ExpectSaved(controller, status, content);
  Expect(status.source_path.starts_with("/storage/") &&
             status.source_path.ends_with("/my \xD0\xB4\xD0\xB0\xD0\xBD\xD1\x96.jsonl"),
         "the upload has no file on the storage node");
  Expect(controller.parts == 3, "the client does not send the file in three parts");
  Expect(confirmed.front() == 0 && confirmed[1] == kPart && confirmed[2] == 2 * kPart,
         "the progress is not that of the storage node");
  // A completed upload stays as it is.
  Expect(controller.Upload(file, progress, status.id).state == "completed" &&
             controller.parts == 3,
         "a completed upload starts again");
}

// Pauses after the first part, then continues with a new object.
void TestPause(Controller& controller) {
  const auto content = Content('b');
  const auto file = controller.AddFile("pause.jsonl", content);
  controller.parts = 0;
  Progress pausing([](const UploadStatus& status) { return status.confirmed_bytes < kPart; });
  const auto paused = controller.Upload(file, pausing);
  Expect(paused.state == "paused" && paused.confirmed_bytes == kPart,
         "the handler does not pause the upload: " + paused.state);

  // Wrong files: nothing is sent, and the upload stays paused.
  auto changed = content;
  changed[5] = '#';
  Progress progress;
  fs::create_directories(controller.folder / "changed");
  const auto changed_file = controller.AddFile("changed/pause.jsonl", changed);
  Expect(controller.Refused(changed_file, progress, paused.id).contains("is different"),
         "another content continues the upload");
  const auto renamed = controller.AddFile("other.jsonl", content);
  Expect(controller.Refused(renamed, progress, paused.id).contains("another name or size"),
         "another name continues the upload");
  controller.AddFile("changed/pause.jsonl", content + "x");
  Expect(controller.Refused(changed_file, progress, paused.id).contains("another name or size"),
         "another size continues the upload");
  Expect(controller.StateOf(paused.id) == "paused" && controller.parts == 1,
         "a wrong file changes the upload");

  controller.lose_resume = true;
  try {
    controller.Upload(file, progress, paused.id);
    Expect(false, "a lost answer is no error");
  } catch (const naim::client::ClientTransportError&) {
  }
  Expect(controller.StateOf(paused.id) == "paused", "the upload runs after a lost answer");

  ExpectSaved(controller, controller.Upload(file, progress, paused.id), content);
  Expect(controller.parts == 3, "the client sends confirmed bytes again");
}

void TestChangedFile(const Controller& controller, const std::string& content) {
  const auto shrinking = controller.AddFile("shrinking.jsonl", content);
  Progress shrink([&](const UploadStatus& status) {
    if (status.confirmed_bytes == kPart) {
      fs::resize_file(shrinking, kPart + 10);
    }
    return true;
  });
  Expect(controller.Refused(shrinking, shrink).contains("changed during"),
         "a shorter file is complete");
  Expect(controller.StateOf(shrink.last.id) == "paused", "a changed file is not paused");

  // The same size, but another content.
  const auto edited = controller.AddFile("edited.jsonl", content);
  Progress edit([&](const UploadStatus& status) {
    if (status.confirmed_bytes == kPart) {
      auto other = content;
      other[0] = '#';
      const auto time = fs::last_write_time(edited);
      controller.AddFile("edited.jsonl", other);
      fs::last_write_time(edited, time + 2s);
    }
    return true;
  });
  Expect(controller.Refused(edited, edit).contains("changed during"),
         "a file with another content is complete");
}

// After each error the upload is paused and can continue.
void TestErrors(Controller& controller) {
  const auto content = Content('c');
  const auto file = controller.AddFile("errors.jsonl", content);
  Progress refused([&](const UploadStatus& status) {
    controller.refuse_part = status.confirmed_bytes == kPart;
    return true;
  });
  const auto text = controller.Refused(file, refused);
  Expect(text.contains("503") && text.contains("not now"), "another error for a refusal: " + text);
  const auto id = refused.last.id;
  Expect(controller.StateOf(id) == "paused", "the upload is not paused after a refusal");

  Progress progress;
  controller.refuse_part = false;
  controller.fail_storage = true;
  const auto failed = controller.Refused(file, progress, id);
  Expect(failed.contains("failed") && failed.contains("the disk is full"),
         "another error of the storage node: " + failed);

  Progress throwing([](const UploadStatus& status) {
    if (status.state == "uploading") {
      throw std::domain_error("the handler");
    }
    return true;
  });
  try {
    controller.Upload(file, throwing, id);
    Expect(false, "an exception of the handler is lost");
  } catch (const std::domain_error&) {
  }
  Expect(controller.StateOf(id) == "paused", "the upload is not paused after an exception");
  ExpectSaved(controller, controller.Upload(file, progress, id), content);

  Expect(controller.Refused(controller.AddFile("renamed", content), progress, id)
             .contains("another name or size"),
         "a completed upload accepts another file");

  TestChangedFile(controller, content);
}

// The state of an upload changes while the client sends it.
void TestOtherPrograms(Controller& controller) {
  const auto content = Content('d');
  const auto file = controller.AddFile("shared.jsonl", content);
  const auto client = controller.Connect(controller.admin);
  const auto command = [&](const std::string& id, const std::string& action) {
    client.Call({.operation = "training.uploads.command",
                 .arguments = {{"id", id}, {"action", action}},
                 .body = json::object()});
  };
  Progress paused([&](const UploadStatus& status) {
    if (status.confirmed_bytes == kPart) {
      command(status.id, "pause");
    }
    return true;
  });
  Expect(controller.Refused(file, paused).contains("409"),
         "the client sends a part of a paused upload");

  // The pause fails, so the upload is still active for the next object.
  const auto id = paused.last.id;
  Progress stopping([](const UploadStatus& status) { return status.state != "uploading"; });
  controller.refuse_pause = true;
  Expect(controller.Refused(file, stopping, id).contains("did not pause"),
         "a pause that fails is not an error");
  Expect(controller.StateOf(id) == "uploading", "the upload is not active");
  Progress progress;
  ExpectSaved(controller, controller.Upload(file, progress, id), content);

  Progress cancelled([&](const UploadStatus& status) {
    command(status.id, "cancel");
    return true;
  });
  Expect(!controller.Refused(file, cancelled).empty(), "a cancelled upload is complete");
  Expect(controller.Refused(file, progress, cancelled.last.id).contains("state cancelled"),
         "a cancelled upload continues");
}

void TestWrongRequests(const Controller& controller) {
  Progress progress;
  Expect(controller.Refused(controller.folder / "missing", progress).contains("Cannot read"),
         "a missing file has another error");
  Expect(controller.Refused(controller.AddFile("empty", ""), progress).contains("is empty"),
         "an empty file has another error");
  const auto file = controller.AddFile("file", "content");
  Expect(controller.Refused(file, progress, std::string(32, 'a')).contains("404"),
         "an unknown upload has another error");
  const auto client = controller.Connect("wrong");
  try {
    FileUpload(client, progress, {.file = file, .node_name = "store01"}).Run();
    Expect(false, "a caller without the right uploads a file");
  } catch (const UploadError& error) {
    Expect(std::string(error.what()).contains("403"), "another error for a wrong caller");
  }
}

void TestWrongAnswers() {
  std::string answer;
  httplib::Server server;
  server.Post(".*", [&](const httplib::Request&, httplib::Response& response) {
    response.set_content(answer, "application/json");
  });
  const auto port = server.bind_to_any_port("127.0.0.1");
  const auto file = fs::temp_directory_path() / ("naim-upload-" + std::to_string(getpid()));
  std::ofstream(file) << "content";
  const Client client("http://127.0.0.1:" + std::to_string(port), {});
  std::thread thread([&] { server.listen_after_bind(); });
  server.wait_until_ready();
  const auto state = [](std::uint64_t confirmed, std::uint64_t part) {
    return json{{"upload",
                 {{"id", "a"},
                  {"status", "uploading"},
                  {"committed_offset", confirmed},
                  {"size_bytes", 7},
                  {"file_name", "content"},
                  {"prefix_sha256", ""},
                  {"max_chunk_bytes", part}}}}
        .dump();
  };
  std::string missed;
  for (const auto& wrong : {std::string("{}"), std::string("[]"), state(8, 1), state(0, 0),
                            state(0, std::uint64_t{1} << 40)}) {
    answer = wrong;
    Progress progress;
    try {
      FileUpload(client, progress, {.file = file, .node_name = "store01"}, 1ms).Run();
      missed = wrong;
    } catch (const naim::client::ClientTransportError&) {
      // This is the correct error.
    } catch (const std::exception&) {
      missed = wrong;
    }
  }
  server.stop();
  thread.join();
  fs::remove(file);
  Expect(missed.empty(), "the client accepts " + missed);
}

}  // namespace

int file_upload_tests() {
  Controller controller;
  TestUpload(controller);
  TestPause(controller);
  TestErrors(controller);
  TestOtherPrograms(controller);
  TestWrongRequests(controller);
  TestWrongAnswers();
  return 0;
}
