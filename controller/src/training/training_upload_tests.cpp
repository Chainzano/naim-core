#include "training/training_uploads.h"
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
  const auto check = [](bool ok, const char* message) { if (!ok) throw std::runtime_error(message); };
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
    host.capabilities_json = R"({"runtime_capabilities":{"training_upload":1}})";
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
    check(store.TransitionClaimedHostAssignment(assignment, naim::HostAssignmentStatus::Applied, "paused"), "the earlier upload assignment did not end");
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
  } catch (...) {
    fs::remove_all(root);
    throw;
  }
  fs::remove_all(root);
  return 0;
}
