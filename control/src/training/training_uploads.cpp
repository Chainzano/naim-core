#include "naim/control/training/training_uploads.h"
#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <regex>
#include <stdexcept>
#include <utility>
#include <vector>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
constexpr auto setting = "training.uploads.v1";
constexpr std::uint64_t chunk_bytes = 4 * 1024 * 1024;
constexpr std::uint64_t max_file_bytes = 8ULL * 1024 * 1024 * 1024 * 1024;
constexpr long long ttl_seconds = 24 * 60 * 60;
long long Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}
bool Active(const Json& upload) {
  return upload.at("status") == "uploading" || upload.at("status") == "checking";
}
bool Hash(const std::string& value) {
  return std::regex_match(value, std::regex("[a-f0-9]{64}"));
}
Json Public(const Json& upload) {
  auto result = upload;
  result.erase("chunk");
  result.erase("owner_id");
  result.erase("expected_sha256");
  result["max_chunk_bytes"] = chunk_bytes;
  return result;
}
std::uint64_t Offset(const Json& input, const char* key) {
  if (!input.at(key).is_number_unsigned())
    throw std::invalid_argument("Use a nonnegative integer file offset or size.");
  return input.at(key).get<std::uint64_t>();
}
}  // namespace

std::mutex& TrainingUploads::Mutex() {
  static std::mutex mutex;
  return mutex;
}
TrainingUploads::TrainingUploads(ControllerStore& store, const std::string& db_path)
    : guard_(Mutex()), store_(store),
      root_(fs::path(db_path).parent_path() / "training-upload-buffer"),
      uploads_(Json::parse(store.LoadControllerSetting(setting).value_or("[]"))) {
  if (!uploads_.is_array() || uploads_.size() > 100)
    throw std::runtime_error("The Training upload registry is invalid.");
  fs::create_directories(root_);
  if (fs::is_symlink(root_) || !fs::is_directory(root_))
    throw std::runtime_error("The Training upload buffer must be a private directory.");
  fs::permissions(root_, fs::perms::owner_all, fs::perm_options::replace);
  bool changed = false;
  for (auto& upload : uploads_) {
    if (upload.at("expires_at").get<long long>() <= Now() &&
        upload.at("status") != "completed" && upload.at("status") != "expired") {
      upload["status"] = "expired";
      DropChunk(upload);
      changed = true;
    } else if (Active(upload)) {
      const auto assignment = store_.LoadHostAssignment(upload.at("assignment_id"));
      if (!assignment || assignment->status == naim::HostAssignmentStatus::Applied ||
          assignment->status == naim::HostAssignmentStatus::Failed ||
          assignment->status == naim::HostAssignmentStatus::Superseded) {
        upload["status"] = "paused";
        upload["error"] = assignment && !assignment->status_message.empty()
            ? assignment->status_message.substr(0, 1000)
            : "The storage worker stopped. Resume from the confirmed file offset.";
        DropChunk(upload);
        changed = true;
      }
    }
  }
  if (changed) Save();
  for (const auto& entry : fs::directory_iterator(root_)) {
    const auto name = entry.path().filename().string();
    if (!std::regex_match(name, std::regex(R"([a-f0-9]{32}\.chunk(\.pending)?)"))) continue;
    const auto id = name.substr(0, 32);
    const auto live = std::find_if(uploads_.begin(), uploads_.end(), [&](const auto& item) {
      return item.at("id") == id && Active(item) && item.contains("chunk");
    });
    if (name.ends_with(".pending") || live == uploads_.end()) fs::remove(entry.path());
  }
}
void TrainingUploads::Save() { store_.UpsertControllerSetting(setting, uploads_.dump()); }
Json& TrainingUploads::Find(const std::string& id) {
  return const_cast<Json&>(std::as_const(*this).Find(id));
}
const Json& TrainingUploads::Find(const std::string& id) const {
  if (!std::regex_match(id, std::regex("[a-f0-9]{32}")))
    throw std::invalid_argument("Select a valid upload.");
  const auto found = std::find_if(uploads_.begin(), uploads_.end(),
                                [&](const auto& item) { return item.at("id") == id; });
  if (found == uploads_.end()) throw std::out_of_range("Upload not found.");
  return *found;
}
void TrainingUploads::CheckOwner(const Json& upload, long long owner, bool admin) const {
  if (!admin && upload.at("owner_id") != owner)
    throw std::out_of_range("Upload not found.");
}
fs::path TrainingUploads::ChunkPath(const std::string& id) const {
  if (!std::regex_match(id, std::regex("[a-f0-9]{32}")))
    throw std::invalid_argument("Invalid upload buffer identity.");
  return root_ / (id + ".chunk");
}
void TrainingUploads::DropChunk(Json& upload) {
  const auto path = ChunkPath(upload.at("id"));
  fs::remove(path);
  fs::remove(path.string() + ".pending");
  upload.erase("chunk");
}
void TrainingUploads::Queue(Json& upload) {
  std::size_t active = 0;
  for (const auto& item : uploads_) {
    if (item.at("id") == upload.at("id") || !Active(item)) continue;
    ++active;
    if (item.at("node_name") == upload.at("node_name"))
      throw std::logic_error("This storage node already receives an upload. Pause it or wait for completion.");
  }
  if (active >= 4)
    throw std::logic_error("Four uploads are active. Pause one or wait for completion.");
  const auto host = store_.LoadRegisteredHost(upload.at("node_name"));
  if (!host || host->registration_state != "registered" ||
      host->session_state != "connected" ||
      (!host->storage_role_enabled && host->derived_role != "storage"))
    throw std::invalid_argument("Choose a connected registered storage node.");
  if (Json::parse(host->capabilities_json).value("runtime_capabilities", Json::object())
          .value("training_upload", 0) < 1)
    throw std::invalid_argument("Update the storage worker before uploading files.");
  HostAssignment assignment;
  assignment.node_name = host->node_name;
  assignment.assignment_type = "training-storage-upload";
  assignment.plane_name = "training-upload:" + upload.at("id").get<std::string>();
  assignment.desired_generation = 1;
  assignment.desired_state_json = Json{{"upload_id", upload.at("id")}}.dump();
  store_.EnqueueHostAssignments({assignment}, "receive Training source upload");
  const auto saved = store_.LoadHostAssignments(host->node_name, std::nullopt, assignment.plane_name);
  upload["assignment_id"] = saved.back().id;
  const bool finishing = upload.contains("expected_sha256") && upload.at("committed_offset") == upload.at("size_bytes");
  upload["status"] = finishing ? "checking" : "uploading";
  upload["expires_at"] = Now() + ttl_seconds;
  upload.erase("error");
  if (!finishing) upload.erase("expected_sha256");
}
Json TrainingUploads::List(long long owner, bool admin) const {
  auto values = Json::array();
  for (const auto& upload : uploads_)
    if (admin || upload.at("owner_id") == owner) values.push_back(Public(upload));
  return values;
}
Json TrainingUploads::Create(long long owner, const Json& input) {
  const auto name = input.at("file_name").get<std::string>();
  const auto size = Offset(input, "size_bytes");
  if (name.empty() || name.size() > 255 || name.front() == '.' ||
      name.find_first_of("/\\") != std::string::npos ||
      std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }) ||
      size == 0 || size > max_file_bytes)
    throw std::invalid_argument("Select a nonempty file up to 8 TiB with a plain visible file name.");
  while (uploads_.size() >= 100) {
    const auto old = std::find_if(uploads_.begin(), uploads_.end(), [](const auto& item) {
      return item.at("status") == "completed" || item.at("status") == "cancelled" || item.at("status") == "expired";
    });
    if (old == uploads_.end()) throw std::logic_error("Close an older upload before creating another one.");
    DropChunk(*old);
    uploads_.erase(old);
  }
  const auto id = naim::ComputeSha256Hex(naim::RandomTokenBase64()).substr(0, 32);
  Json upload = {{"id", id}, {"owner_id", owner}, {"file_name", name},
                 {"node_name", input.at("node_name")}, {"size_bytes", size},
                 {"last_modified", input.value("last_modified", 0LL)},
                 {"committed_offset", 0ULL}, {"prefix_sha256", naim::ComputeSha256Hex("")},
                 {"relative_path", "training/uploads/" + id + "/" + name},
                 {"created_at", Now()}, {"expires_at", Now() + ttl_seconds}};
  Queue(upload);
  uploads_.push_back(upload);
  Save();
  return Public(upload);
}
Json TrainingUploads::Read(long long owner, bool admin, const std::string& id) const {
  const auto& upload = Find(id);
  CheckOwner(upload, owner, admin);
  return Public(upload);
}
Json TrainingUploads::Command(long long owner, bool admin, const std::string& id,
                              const std::string& action, const Json& input) {
  auto& upload = Find(id);
  CheckOwner(upload, owner, admin);
  const auto status = upload.at("status");
  if ((status == "cancelled" && action == "cancel") ||
      (status == "paused" && action == "pause") ||
      (status == "completed" && action == "finish" && input.value("sha256", std::string{}) == upload.at("sha256").get<std::string>()))
    return Public(upload);
  if (status == "completed" || status == "cancelled" || status == "expired")
    throw std::logic_error("This upload has ended. Select its saved file or create another upload.");
  if (action == "resume") {
    Queue(upload);
  } else if (action == "pause" || action == "cancel") {
    upload["status"] = action == "pause" ? "paused" : "cancelled";
    DropChunk(upload);
  } else if (action == "finish") {
    const auto sha = input.at("sha256").get<std::string>();
    if (!Active(upload) || upload.contains("chunk") ||
        upload.at("committed_offset") != upload.at("size_bytes") || !Hash(sha) || sha != upload.at("prefix_sha256").get<std::string>())
      throw std::logic_error("Wait until storage confirms every file byte before finishing.");
    upload["expected_sha256"] = sha;
    upload["status"] = "checking";
  } else if (action == "chunk") {
    if (upload.at("status") != "uploading")
      throw std::logic_error("Resume this upload before sending file bytes.");
    const auto offset = Offset(input, "offset");
    const auto encoded = input.at("data_base64").get<std::string>();
    if (encoded.size() > 4 * ((chunk_bytes + 2) / 3))
      throw std::invalid_argument("The file chunk exceeds 4 MiB.");
    const auto bytes = naim::DecodeBytesBase64(encoded);
    const auto sha = input.at("sha256").get<std::string>();
    const auto prefix = input.at("prefix_sha256").get<std::string>();
    if (offset != upload.at("committed_offset").get<std::uint64_t>() ||
        bytes.empty() || bytes.size() > chunk_bytes ||
        bytes.size() > upload.at("size_bytes").get<std::uint64_t>() - offset ||
        !Hash(sha) || !Hash(prefix) ||
        naim::ComputeSha256Hex(std::string(bytes.begin(), bytes.end())) != sha)
      throw std::invalid_argument("The file chunk offset, size or checksum does not match.");
    if (upload.contains("chunk")) {
      const auto& chunk = upload.at("chunk");
      if (chunk.at("sha256") == sha && chunk.at("size_bytes") == bytes.size() && chunk.at("prefix_sha256") == prefix)
        return Public(upload);
      throw std::logic_error("Wait for storage to confirm the previous chunk.");
    }
    const auto path = ChunkPath(id);
    if (fs::is_symlink(path) || fs::is_symlink(path.string() + ".pending"))
      throw std::runtime_error("The upload buffer path is not a regular file.");
    std::ofstream stream(path.string() + ".pending", std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    stream.close();
    if (!stream) throw std::runtime_error("Cannot stage the upload chunk.");
    fs::rename(path.string() + ".pending", path);
    upload["chunk"] = {{"offset", offset}, {"size_bytes", bytes.size()}, {"sha256", sha}, {"prefix_sha256", prefix}};
  } else throw std::invalid_argument("Choose a supported upload action.");
  upload["updated_at"] = Now();
  if (Active(upload)) upload["expires_at"] = Now() + ttl_seconds;
  Save();
  return Public(upload);
}
Json TrainingUploads::Exchange(const std::string& node, const Json& input) {
  auto& upload = Find(input.at("upload_id"));
  if (upload.at("node_name") != node)
    throw std::out_of_range("Upload not found for this storage node.");
  if (input.at("assignment_id") != upload.at("assignment_id"))
    return {{"state", "superseded"}};
  const auto assignment = store_.LoadHostAssignment(upload.at("assignment_id"));
  if (!assignment || assignment->node_name != node ||
      assignment->assignment_type != "training-storage-upload" || assignment->status != naim::HostAssignmentStatus::Claimed)
    throw std::logic_error("Claim the upload assignment before receiving file bytes.");
  if (!Active(upload)) return {{"state", upload.at("status")}};
  const auto committed = upload.at("committed_offset").get<std::uint64_t>();
  const auto offset = input.contains("offset") ? Offset(input, "offset") : committed;
  if (offset != committed) {
    if (!upload.contains("chunk") || offset != committed + upload.at("chunk").at("size_bytes").get<std::uint64_t>() ||
        input.value("chunk_sha256", std::string{}) != upload.at("chunk").at("sha256").get<std::string>())
      throw std::invalid_argument("Storage must acknowledge the exact staged chunk.");
    upload["committed_offset"] = offset;
    upload["prefix_sha256"] = upload.at("chunk").at("prefix_sha256");
    upload.erase("chunk");
    upload["expires_at"] = Now() + ttl_seconds;
    Save();
    // A crash after the metadata commit can leave an unused bounded file. It
    // cannot repeat an acknowledged chunk or advance the offset a second time.
    fs::remove(ChunkPath(upload.at("id")));
  }
  const auto state = input.value("state", std::string{});
  if (state == "paused" || state == "failed") {
    upload["status"] = state;
    upload["error"] = input.value("error", std::string{}).substr(0, 1000);
    DropChunk(upload);
    Save();
    return {{"state", state}};
  }
  if (state == "completed") {
    if (upload.at("status") != "checking" || offset != upload.at("size_bytes").get<std::uint64_t>() ||
        input.at("sha256") != upload.at("expected_sha256"))
      throw std::invalid_argument("The saved file checksum does not match the browser's complete file.");
    const auto host = store_.LoadRegisteredHost(node);
    if (!host || host->registration_state != "registered")
      throw std::invalid_argument("The upload storage node is no longer registered.");
    const fs::path source_root(Json::parse(host->capabilities_json).value("storage_root", std::string{}));
    if (!source_root.is_absolute() || source_root == source_root.root_path())
      throw std::invalid_argument("The storage node must advertise its dedicated source directory.");
    upload["source_path"] = (source_root / upload.at("relative_path").get<std::string>()).lexically_normal().string();
    upload["status"] = "completed";
    upload["sha256"] = input.at("sha256");
    upload["completed_at"] = Now();
    Save();
    return {{"state", "completed"}};
  }
  Json response = {{"state", "pending"}, {"file_name", upload.at("file_name")},
                   {"relative_path", upload.at("relative_path")}, {"file_size_bytes", upload.at("size_bytes")},
                   {"committed_offset", upload.at("committed_offset")},
                   {"committed_prefix_sha256", upload.at("prefix_sha256")}};
  if (upload.contains("chunk") && !input.value("metadata_only", false)) {
    const auto path = ChunkPath(upload.at("id"));
    if (fs::is_symlink(path) || !fs::is_regular_file(path) ||
        fs::file_size(path) != upload.at("chunk").at("size_bytes").get<std::uint64_t>() ||
        naim::ComputeFileSha256Hex(path.string()) != upload.at("chunk").at("sha256").get<std::string>()) {
      upload["status"] = "paused";
      upload["error"] = "The buffered chunk was lost. Resume the upload from the confirmed storage offset.";
      DropChunk(upload);
      Save();
      return {{"state", "paused"}};
    }
    std::ifstream stream(path, std::ios::binary);
    std::vector<unsigned char> bytes(static_cast<std::size_t>(fs::file_size(path)));
    stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!stream) throw std::runtime_error("Cannot read the buffered upload chunk.");
    response.update(upload.at("chunk"));
    response["state"] = "chunk";
    response["data_base64"] = naim::EncodeBytesBase64(bytes);
  } else if (upload.at("status") == "checking") {
    response["state"] = "finish";
    response["sha256"] = upload.at("expected_sha256");
  }
  return response;
}
}  // namespace naim::controller
