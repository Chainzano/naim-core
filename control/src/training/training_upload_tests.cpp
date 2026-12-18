#include "naim/control/training/training_uploads.h"
#include "naim/host/state_apply/hostd_training_upload.h"
#include "naim/security/crypto_utils.h"

#include <chrono>
#include <fstream>
#include <stdexcept>

int training_upload_tests() {
  using Json = nlohmann::json;
  namespace fs = std::filesystem;
  const auto root = fs::temp_directory_path() /
      ("naim-upload-check-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root);
  const auto db = (root / "controller.sqlite").string();
  const auto check = [](bool ok, const std::string& message) { if (!ok) throw std::runtime_error(message); };
  const auto rejects = [&](auto operation, const char* message) {
    bool rejected = false;
    try { operation(); } catch (const std::exception&) { rejected = true; }
    check(rejected, message);
  };
  try {
    naim::ControllerStore store(db);
    store.Initialize();
    naim::RegisteredHostRecord host;
    host.node_name = "store01";
    host.registration_state = "registered";
    host.session_state = "connected";
    host.storage_role_enabled = true;
    host.capabilities_json = Json{{"storage_root", (root / "storage").string()}, {"runtime_capabilities", {{"training_upload", 1}}}}.dump();
    store.UpsertRegisteredHost(host);
    const std::string data = "private-file-content-canary-734836";
    const auto sha = naim::ComputeSha256Hex(data);
    const auto metadata = Json{{"file_name", "data.jsonl"}, {"node_name", "store01"},
                               {"size_bytes", std::uint64_t(data.size())}};
    const auto call = [&](auto operation) {
      naim::controller::TrainingUploads uploads(store, db);
      return operation(uploads);
    };
    auto upload = call([&](auto& uploads) { return uploads.Create(42, metadata); });
    const std::string id = upload.at("id");
    int assignment = upload.at("assignment_id");
    check(upload.at("committed_offset") == 0 && upload.at("max_chunk_bytes") == 4 * 1024 * 1024,
          "an upload allocated file bytes or lost its bounded chunk limit");
    rejects([&] { call([&](auto& uploads) { return uploads.Read(43, false, id); }); },
            "another operator read a private upload session");
    rejects([&] { call([&](auto& uploads) { return uploads.Create(43, metadata); }); },
            "concurrent uploads occupied the same storage worker");
    for (const auto* name : {"../escape", ".private", "dir/file", "dir\\file"}) {
      auto bad = metadata; bad["file_name"] = name;
      rejects([&] { call([&](auto& uploads) { return uploads.Create(42, bad); }); },
              "upload creation accepted an unsafe file name");
    }
    const auto exchange = [&](Json body) {
      body["upload_id"] = id; body["assignment_id"] = assignment;
      return call([&](auto& uploads) { return uploads.Exchange("store01", body); });
    };
    rejects([&] { exchange(Json::object()); }, "an unclaimed worker received upload bytes");
    const auto claimed = store.ClaimNextHostAssignment("store01");
    check(claimed && claimed->id == assignment, "the storage worker could not claim its upload");
    check(exchange(Json::object()).at("state") == "pending", "a new upload was not waiting for the browser");
    const auto chunk = [&](const std::string& bytes, std::uint64_t offset, const std::string& prefix) {
      return Json{{"offset", offset}, {"sha256", naim::ComputeSha256Hex(bytes)}, {"prefix_sha256", prefix},
                  {"data_base64", naim::EncodeBytesBase64(std::vector<unsigned char>(bytes.begin(), bytes.end()))}};
    };
    const auto first = data.substr(0, 8);
    const auto prefix = naim::ComputeSha256Hex(first);
    auto payload = chunk(first, 0, prefix);
    auto bad = payload; bad["sha256"] = sha;
    rejects([&] { call([&](auto& uploads) { return uploads.Command(42, false, id, "chunk", bad); }); },
            "an invalid chunk checksum was staged");
    upload = call([&](auto& uploads) { return uploads.Command(42, false, id, "chunk", payload); });
    check(upload.at("committed_offset") == 0 && !upload.contains("chunk"), "browser progress advanced before durable storage acknowledgement");
    call([&](auto& uploads) { return uploads.Command(42, false, id, "chunk", payload); });
    const auto received = exchange(Json::object());
    check(received.at("state") == "chunk" && received.at("file_size_bytes") == data.size(),
          "a restarted controller lost its staged chunk or complete file size");
    check(received.at("committed_prefix_sha256") == naim::ComputeSha256Hex("") && received.at("prefix_sha256") == prefix,
          "committed and pending prefix identities were confused");
    check(store.LoadControllerSetting("training.uploads.v1")->find(payload.at("data_base64").get<std::string>()) == std::string::npos &&
              store.LoadControllerSetting("training.uploads.v1")->find(data) == std::string::npos,
          "file content was written into the controller database");
    auto ack = Json{{"offset", std::uint64_t(first.size())}, {"chunk_sha256", prefix}};
    check(exchange(ack).at("state") == "pending", "the checked storage acknowledgement was not consumed");
    check(exchange(ack).at("committed_offset") == first.size(), "a duplicate acknowledgement advanced the offset twice");
    check(!fs::exists(root / "training-upload-buffer" / (id + ".chunk")), "an acknowledged chunk remained buffered");
    call([&](auto& uploads) { return uploads.Command(42, false, id, "pause", Json::object()); });
    check(exchange(ack).at("state") == "paused", "a paused upload continued sending chunks");
    upload = call([&](auto& uploads) { return uploads.Command(42, false, id, "resume", Json::object()); });
    check(exchange(ack).at("state") == "superseded", "an earlier worker attempt retained its upload grant");
    check(store.LoadHostAssignment(assignment)->status == naim::HostAssignmentStatus::Superseded,
          "a resumed upload did not supersede its earlier worker assignment");
    assignment = upload.at("assignment_id");
    const auto resumed = store.ClaimNextHostAssignment("store01");
    check(resumed && resumed->id == assignment, "the resumed upload could not be claimed");
    check(exchange(Json::object()).at("committed_offset") == first.size(), "resume discarded confirmed file bytes");
    const auto tail = data.substr(first.size());
    call([&](auto& uploads) { return uploads.Command(42, false, id, "chunk", chunk(tail, first.size(), sha)); });
    exchange({{"offset", std::uint64_t(data.size())}, {"chunk_sha256", naim::ComputeSha256Hex(tail)}});
    rejects([&] { call([&](auto& uploads) { return uploads.Command(42, false, id, "finish", {{"sha256", prefix}}); }); },
            "finish accepted a file hash different from the confirmed complete prefix");
    call([&](auto& uploads) { return uploads.Command(42, false, id, "finish", {{"sha256", sha}}); });
    check(exchange({{"offset", std::uint64_t(data.size())}}).at("state") == "finish", "the worker did not receive the complete-file check");
    rejects([&] { exchange({{"offset", std::uint64_t(data.size())}, {"state", "completed"}, {"sha256", prefix}}); },
            "a different storage file hash was accepted");
    check(exchange({{"offset", std::uint64_t(data.size())}, {"state", "completed"}, {"sha256", sha}}).at("state") == "completed",
          "the exact saved storage file did not complete its upload");
    check(call([&](auto& uploads) { return uploads.Read(42, false, id); }).at("sha256") == sha,
          "the completed source did not expose its canonical checksum");
    auto next = call([&](auto& uploads) { return uploads.Create(42, metadata); });
    const std::string next_id = next.at("id");
    assignment = next.at("assignment_id");
    // The previous applied transition is normally performed after the worker's final acknowledgement.
    store.TransitionClaimedHostAssignment(resumed->id, naim::HostAssignmentStatus::Applied, "complete");
    const auto next_claim = store.ClaimNextHostAssignment("store01");
    check(next_claim && next_claim->id == assignment, "another source upload was not queued");
    call([&](auto& uploads) { return uploads.Command(42, false, next_id, "chunk", payload); });
    fs::remove(root / "training-upload-buffer" / (next_id + ".chunk"));
    const auto lost = call([&](auto& uploads) { return uploads.Exchange("store01", {{"upload_id", next_id}, {"assignment_id", assignment}}); });
    check(lost.at("state") == "paused", "a lost controller chunk was treated as complete source data");
    call([&](auto& uploads) { return uploads.Command(42, false, next_id, "cancel", Json::object()); });
    auto registry = Json::parse(*store.LoadControllerSetting("training.uploads.v1"));
    registry.back()["status"] = "uploading"; registry.back()["expires_at"] = 1;
    store.UpsertControllerSetting("training.uploads.v1", registry.dump());
    check(call([&](auto& uploads) { return uploads.Read(42, false, next_id); }).at("status") == "expired",
          "an expired upload retained its transfer grant");
    store.TransitionClaimedHostAssignment(next_claim->id, naim::HostAssignmentStatus::Applied, "expired");
    const auto storage = root / "storage";
    fs::create_directories(storage);
    const std::string content = std::string(5000, 'x') + "\nUTF-8 storage check: голос\n";
    const auto content_sha = naim::ComputeSha256Hex(content);
    Json source_meta = metadata;
    source_meta["size_bytes"] = std::uint64_t(content.size());
    auto source = call([&](auto& uploads) { return uploads.Create(42, source_meta); });
    const std::string source_id = source.at("id");
    int source_assignment = source.at("assignment_id");
    check(store.ClaimNextHostAssignment("store01")->id == source_assignment, "the source receiver was not claimed");
    bool pause_once = true, lose_final_ack = true;
    std::vector<Json> reports;
    const auto transport = [&](const Json& input) -> Json {
      if (input.value("state", std::string{}) == "completed" && lose_final_ack) {
        lose_final_ack = false;
        throw std::runtime_error("fixture lost final acknowledgement");
      }
      naim::controller::TrainingUploads uploads(store, db);
      auto response = uploads.Exchange("store01", input);
      auto current = uploads.Read(42, false, source_id);
      const auto confirmed = current.at("committed_offset").get<std::uint64_t>();
      if (pause_once && confirmed > 0 && current.at("status") == "uploading") {
        pause_once = false;
        uploads.Command(42, false, source_id, "pause", Json::object());
        return uploads.Exchange("store01", input);
      }
      if (current.at("status") == "uploading") {
        if (confirmed < content.size()) {
          const auto bytes = content.substr(confirmed, 1024);
          uploads.Command(42, false, source_id, "chunk", chunk(bytes, confirmed,
              naim::ComputeSha256Hex(content.substr(0, confirmed + bytes.size()))));
        } else uploads.Command(42, false, source_id, "finish", {{"sha256", content_sha}});
        response = uploads.Exchange("store01", input);
      }
      return response;
    };
    const auto receive = [&] {
      return naim::hostd::ReceiveTrainingUpload(storage.string(), source_id, source_assignment,
          transport, [&](const Json& report) { reports.push_back(report); });
    };
    check(receive().at("state") == "paused", "a requested pause did not stop the storage receiver");
    const auto directory = storage / "training/uploads" / source_id;
    check(fs::file_size(directory / ".upload.part") == 1024, "pause discarded or advanced confirmed storage bytes");
    store.TransitionClaimedHostAssignment(source_assignment, naim::HostAssignmentStatus::Applied, "paused");
    source = call([&](auto& uploads) { return uploads.Command(42, false, source_id, "resume", Json::object()); });
    source_assignment = source.at("assignment_id");
    check(store.ClaimNextHostAssignment("store01")->id == source_assignment, "the resumed receiver was not claimed");
    bool acknowledgement_lost = false;
    try { receive(); }
    catch (const std::exception& error) {
      check(std::string(error.what()) == "fixture lost final acknowledgement",
            "storage reception failed before the final acknowledgement: " + std::string(error.what()));
      acknowledgement_lost = true;
    }
    check(acknowledgement_lost, "the lost final acknowledgement was not exercised");
    const auto target = directory / "data.jsonl";
    check(fs::is_regular_file(target) && naim::ComputeFileSha256Hex(target.string()) == content_sha,
          "the receiver did not retain the exact checked file before its final acknowledgement");
    store.TransitionClaimedHostAssignment(source_assignment, naim::HostAssignmentStatus::Failed, "lost final acknowledgement");
    source = call([&](auto& uploads) { return uploads.Command(42, false, source_id, "resume", Json::object()); });
    check(source.at("status") == "checking", "recovery discarded the expected hash after final file publication");
    source_assignment = source.at("assignment_id");
    check(store.ClaimNextHostAssignment("store01")->id == source_assignment, "the final acknowledgement recovery was not claimed");
    check(receive().at("state") == "completed", "a saved exact file could not recover its final acknowledgement");
    check(!fs::exists(directory / ".upload.part"), "completion retained an unnecessary upload working file");
    check(call([&](auto& uploads) { return uploads.Read(42, false, source_id); }).at("sha256") == content_sha,
          "the complete browser-to-storage transfer lost its canonical checksum");
    check(!reports.empty() && Json(reports).dump().find(content) == std::string::npos,
          "storage progress included uploaded file contents");
    const auto outside = root / "outside";
    fs::create_directories(outside);
    const auto untrusted_storage = root / "untrusted-storage";
    fs::create_directories(untrusted_storage);
    fs::create_directory_symlink(outside, untrusted_storage / "training");
    rejects([&] {
      naim::hostd::ReceiveTrainingUpload(untrusted_storage.string(), std::string(32, 'a'), 1,
          [](const Json&) -> Json { throw std::runtime_error("directory validation must happen first"); },
          [](const Json&) {});
    }, "the storage upload receiver accepted a symlink outside its registered root");
    check(fs::is_empty(outside), "an upload wrote outside its registered storage directory");
  } catch (...) {
    fs::remove_all(root);
    throw;
  }
  fs::remove_all(root);
  return 0;
}
