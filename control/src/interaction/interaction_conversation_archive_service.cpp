#include "naim/control/interaction/interaction_conversation_archive_service.h"

#include <chrono>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <stdexcept>

#include <zstd.h>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/interaction/interaction_conversation_payload_builder.h"
#include "naim/control/interaction/interaction_conversation_record_builder.h"
#include "naim/core/atomic_file.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/store_transaction.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr int kArchiveAgeSeconds = 7 * 24 * 60 * 60;
constexpr int kArchiveSweepBatchSize = 8;
constexpr int kZstdCompressionLevel = 3;

class ArchiveSweep {
 public:
  using Clock = std::chrono::steady_clock;

  ArchiveSweep(const std::string& db_path, Clock::duration interval) {
    const auto now = Clock::now();
    const std::lock_guard lock(mutex_);
    auto& state = states_[db_path];
    if (state.running ||
        (state.last_started && now - *state.last_started < interval)) {
      return;
    }
    state.running = true;
    state.last_started = now;
    state_ = &state;
  }

  ArchiveSweep(const ArchiveSweep&) = delete;
  ArchiveSweep& operator=(const ArchiveSweep&) = delete;

  ~ArchiveSweep() {
    if (state_) {
      const std::lock_guard lock(mutex_);
      state_->running = false;
    }
  }

  explicit operator bool() const { return state_ != nullptr; }

  std::vector<naim::InteractionSessionRecord> LoadBatch(
      naim::ControllerStore& store, const std::string& cutoff) {
    auto sessions = store.LoadArchiveEligibleInteractionSessions(
        cutoff, kArchiveSweepBatchSize, state_->last_used_at, state_->session_id);
    if (sessions.empty() && !state_->last_used_at.empty()) {
      sessions = store.LoadArchiveEligibleInteractionSessions(
          cutoff, kArchiveSweepBatchSize, "", "");
    }

    // Advance past every selected row, even when individual archives fail.
    if (sessions.size() == kArchiveSweepBatchSize) {
      state_->last_used_at = sessions.back().last_used_at;
      state_->session_id = sessions.back().session_id;
    } else {
      state_->last_used_at.clear();
      state_->session_id.clear();
    }
    return sessions;
  }

 private:
  struct State {
    std::optional<Clock::time_point> last_started;
    std::string last_used_at;
    std::string session_id;
    bool running = false;
  };

  static inline std::mutex mutex_;
  static inline std::map<std::string, State> states_;
  State* state_ = nullptr;
};

}  // namespace

InteractionConversationArchiveService::InteractionConversationArchiveService(
    std::chrono::steady_clock::duration sweep_interval)
    : sweep_interval_(sweep_interval) {}

nlohmann::json InteractionConversationArchiveService::ReadArchivePayload(
    const std::string& path, const std::string& checksum) const {
  const std::string compressed = ReadBinaryFile(path);
  if (!checksum.empty() && naim::ComputeSha256Hex(compressed) != checksum) {
    throw std::runtime_error("conversation archive checksum mismatch");
  }
  const auto payload = json::parse(DecompressStringZstd(compressed), nullptr, false);
  if (!payload.is_object()) {
    throw std::runtime_error("conversation archive payload is malformed");
  }
  return payload;
}

std::optional<nlohmann::json> InteractionConversationArchiveService::ReadArchivedMessages(
    naim::ControllerStore& store, const std::string& plane_name,
    const std::string& session_id, const std::string& owner_kind,
    const std::optional<int>& owner_user_id) const {
  const auto archive = store.LoadInteractionArchiveForOwner(
      plane_name, session_id, owner_kind, owner_user_id);
  if (!archive.has_value()) return std::nullopt;
  const auto payload = ReadArchivePayload(
      archive->archive_path, archive->archive_sha256);
  if (!payload.contains("messages") ||
      !payload.at("messages").is_array()) {
    throw std::runtime_error("conversation archive messages are malformed");
  }
  return std::optional<json>(payload.at("messages"));
}

std::optional<InteractionValidationError>
InteractionConversationArchiveService::RestoreArchivedSession(
    naim::ControllerStore& store,
    const std::string& plane_name,
    const std::string& session_id,
    const std::string& owner_kind,
    const std::optional<int>& owner_user_id) const {
  const InteractionConversationPayloadBuilder payload_builder;
  const InteractionConversationRecordBuilder record_builder;
  const auto archive =
      store.LoadInteractionArchiveForOwner(plane_name, session_id, owner_kind, owner_user_id);
  if (!archive.has_value()) {
    return InteractionValidationError{
        "session_not_found",
        "conversation session was not found",
        false,
        json::object(),
    };
  }

  try {
    const json payload = ReadArchivePayload(
        archive->archive_path, archive->archive_sha256);
    const json session_json = payload.value("session", json::object());
    const json messages_json = payload.value("messages", json::array());
    const json summaries_json = payload.value("summaries", json::array());
    if (!session_json.is_object() || !messages_json.is_array() ||
        !summaries_json.is_array()) {
      return InteractionValidationError{
          "session_restore_failed",
          "conversation archive payload is malformed",
          false,
          json::object(),
      };
    }

    naim::InteractionSessionRecord session;
    session.session_id = session_json.value("session_id", session_id);
    session.plane_name = session_json.value("plane_name", plane_name);
    session.owner_kind = session_json.value("owner_kind", owner_kind);
    if (session_json.contains("owner_user_id") &&
        !session_json.at("owner_user_id").is_null()) {
      session.owner_user_id = session_json.at("owner_user_id").get<int>();
    }
    session.auth_session_kind =
        session_json.value("auth_session_kind", std::string{});
    session.state = "active";
    session.last_used_at = UtcNowSqlTimestamp();
    session.archived_at.clear();
    session.archive_path = archive->archive_path;
    session.archive_codec = archive->archive_codec;
    session.archive_sha256 = archive->archive_sha256;
    session.context_state_json =
        payload_builder.JsonString(session_json.value("context_state", json::object()));
    session.latest_prompt_tokens =
        session_json.value("latest_prompt_tokens", 0);
    session.estimated_context_tokens =
        session_json.value("estimated_context_tokens", 0);
    session.compression_state =
        session_json.value("compression_state", std::string{"none"});
    session.created_at = session_json.value("created_at", session.last_used_at);
    session.updated_at = session.last_used_at;
    if (session.session_id != session_id || session.plane_name != plane_name ||
        session.owner_kind != owner_kind || session.owner_user_id != owner_user_id) {
      throw std::runtime_error("conversation archive identity mismatch");
    }

    const auto transaction = store.BeginTransaction();
    const auto current_archive =
        store.LoadInteractionArchiveForOwner(plane_name, session_id, owner_kind, owner_user_id);
    const auto current =
        store.LoadInteractionSessionForOwner(plane_name, session_id, owner_kind, owner_user_id);
    if (!current_archive || current_archive->restore_state == "restored" ||
        current_archive->archive_sha256 != archive->archive_sha256 ||
        current_archive->archive_path != archive->archive_path ||
        (current && current->state != "archived")) {
      return InteractionValidationError{
          "session_conflict", "conversation changed during restore", true, json::object()};
    }
    if (current) {
      session.version = current->version + 1;
      if (!store.UpdateInteractionSessionVersioned(session, current->version)) {
        return InteractionValidationError{
            "session_conflict", "conversation changed during restore", true, json::object()};
      }
    } else {
      session.version = session_json.value("version", 1) + 1;
      store.UpsertInteractionSession(session);
    }

    store.ReplaceInteractionMessages(
        session.session_id,
        record_builder.BuildRestoredMessageRecords(
            session.session_id, messages_json, session.updated_at));
    store.ReplaceInteractionSummaries(
        session.session_id,
        record_builder.BuildRestoredSummaryRecords(
            session.session_id, summaries_json, session.updated_at));

    naim::InteractionArchiveRecord restored_archive = *archive;
    restored_archive.restore_state = "restored";
    restored_archive.updated_at = session.updated_at;
    store.UpsertInteractionArchive(restored_archive);
    transaction->Commit();
    return std::nullopt;
  } catch (const std::exception& error) {
    return InteractionValidationError{
        "session_restore_failed",
        error.what(),
        false,
        json::object(),
    };
  }
}

void InteractionConversationArchiveService::MaybeArchiveInactiveSessions(
    const std::string& db_path) const {
  try {
    ArchiveSweep sweep(db_path, sweep_interval_);
    if (!sweep) {
      return;
    }
    const InteractionConversationPayloadBuilder payload_builder;
    const InteractionConversationRecordBuilder record_builder;
    naim::ControllerStore store(db_path);
    store.Initialize();
    const std::string cutoff = SqlTimestampBeforeSeconds(kArchiveAgeSeconds);
    const auto sessions = sweep.LoadBatch(store, cutoff);
    for (const auto& session : sessions) {
      try {
        const auto messages = store.LoadInteractionMessages(session.session_id);
        const auto summaries = store.LoadInteractionSummaries(session.session_id);

        json archive_payload{
            {"session",
             json{
                 {"session_id", session.session_id},
                 {"plane_name", session.plane_name},
                 {"owner_kind", session.owner_kind},
                 {"owner_user_id",
                  session.owner_user_id.has_value() ? json(*session.owner_user_id)
                                                    : json(nullptr)},
                 {"auth_session_kind", session.auth_session_kind},
                 {"created_at", session.created_at},
                 {"updated_at", session.updated_at},
                 {"context_state", payload_builder.ParseJsonObject(session.context_state_json)},
                 {"latest_prompt_tokens", session.latest_prompt_tokens},
                 {"estimated_context_tokens", session.estimated_context_tokens},
                 {"compression_state", session.compression_state},
                 {"version", session.version},
             }},
            {"messages", record_builder.MessagesForArchive(messages)},
            {"summaries", json::array()},
        };
        for (const auto& summary : summaries) {
          archive_payload["summaries"].push_back(json{
              {"turn_range_start", summary.turn_range_start},
              {"turn_range_end", summary.turn_range_end},
              {"summary", payload_builder.ParseJsonObject(summary.summary_json)},
              {"created_at", summary.created_at},
          });
        }

        const std::filesystem::path archive_path =
            ArchiveRootPath(db_path) / session.plane_name /
            ArchiveFileName(session.session_id);
        const std::string compressed =
            CompressStringZstd(payload_builder.JsonString(archive_payload));
        const std::string checksum = naim::ComputeSha256Hex(compressed);
        if (!IsPlainFileName(session.plane_name) || !IsPlainFileName(session.session_id)) {
          throw std::runtime_error("invalid conversation archive name");
        }

        naim::InteractionSessionRecord archived_session = session;
        archived_session.state = "archived";
        archived_session.archived_at = UtcNowSqlTimestamp();
        archived_session.archive_path = archive_path.string();
        archived_session.archive_codec = "zstd";
        archived_session.archive_sha256 = checksum;
        archived_session.last_used_at = archived_session.archived_at;
        archived_session.updated_at = archived_session.archived_at;
        archived_session.version = session.version + 1;
        const auto transaction = store.BeginTransaction();
        if (!store.UpdateInteractionSessionVersioned(archived_session, session.version)) {
          continue;
        }
        store.ReplaceInteractionMessages(session.session_id, {});
        store.ReplaceInteractionSummaries(session.session_id, {});
        store.UpsertInteractionArchive(naim::InteractionArchiveRecord{
            session.session_id,
            session.plane_name,
            session.owner_kind,
            session.owner_user_id,
            archive_path.string(),
            "zstd",
            checksum,
            archived_session.archived_at,
            "archived",
            archived_session.archived_at,
            archived_session.updated_at,
        });
        // A failed write leaves the live rows intact. Only the transaction
        // that won the version check can publish the archive.
        naim::WriteLocalFileAtomically(archive_path, compressed);
        transaction->Commit();
      } catch (const std::exception& error) {
        std::cerr << "conversation archive skipped one session: " << error.what() << '\n';
      }
    }
  } catch (const std::exception& error) {
    std::cerr << "conversation archive maintenance failed: " << error.what() << '\n';
  }
}

int InteractionConversationArchiveService::RemoveArchiveFiles(
    const std::string& db_path,
    const std::string& plane_name,
    const std::vector<naim::InteractionSessionArchivePaths>& sessions) const {
  namespace fs = std::filesystem;
  if (!IsPlainFileName(plane_name)) {
    throw std::runtime_error("the plane name is not a safe folder name");
  }
  const fs::path root = ArchiveRootPath(db_path);
  // The database folder can be a symbolic link. The archive folders cannot.
  const fs::path folder =
      fs::weakly_canonical(fs::absolute(root.parent_path())) / root.filename() / plane_name;
  if (fs::weakly_canonical(folder) != folder) {
    throw std::runtime_error("the archive folder uses a symbolic link");
  }
  std::vector<fs::path> files;
  for (const auto& session : sessions) {
    if (!IsPlainFileName(session.session_id)) {
      throw std::runtime_error("a session ID is not a safe file name");
    }
    const fs::path file = folder / ArchiveFileName(session.session_id);
    for (const auto& path : session.paths) {
      const fs::path recorded = fs::absolute(path);
      if (recorded.filename() != file.filename() ||
          fs::weakly_canonical(recorded.parent_path()) != folder) {
        throw std::runtime_error(
            "unsafe archive path for session '" + session.session_id + "'");
      }
    }
    const auto status = fs::symlink_status(file);
    if (fs::exists(status) && !fs::is_regular_file(status)) {
      throw std::runtime_error(
          "the archive of session '" + session.session_id + "' is not a regular file");
    }
    files.push_back(file);
  }
  int removed = 0;
  for (const auto& file : files) {
    if (fs::remove(file)) ++removed;
  }
  return removed;
}

std::string InteractionConversationArchiveService::ArchiveFileName(
    const std::string& session_id) {
  return session_id + ".json.zst";
}

bool InteractionConversationArchiveService::IsPlainFileName(const std::string& name) {
  return !name.empty() && name != "." && name != ".." &&
         std::filesystem::path(name).filename() == name;
}

std::string InteractionConversationArchiveService::UtcNowSqlTimestamp() const {
  return ControllerTimeSupport::UtcNowSqlTimestamp();
}

std::string InteractionConversationArchiveService::SqlTimestampBeforeSeconds(
    int seconds) const {
  return ControllerTimeSupport::SqlTimestampAfterSeconds(-seconds);
}

std::filesystem::path InteractionConversationArchiveService::ArchiveRootPath(
    const std::string& db_path) const {
  std::filesystem::path db_file(db_path);
  const std::filesystem::path parent =
      db_file.has_parent_path() ? db_file.parent_path() : std::filesystem::current_path();
  return parent / "interaction-archives";
}

std::string InteractionConversationArchiveService::CompressStringZstd(
    const std::string& input) const {
  std::string output(ZSTD_compressBound(input.size()), '\0');
  const std::size_t compressed_size = ZSTD_compress(
      output.data(),
      output.size(),
      input.data(),
      input.size(),
      kZstdCompressionLevel);
  if (ZSTD_isError(compressed_size) != 0) {
    throw std::runtime_error(
        "failed to compress interaction archive: " +
        std::string(ZSTD_getErrorName(compressed_size)));
  }
  output.resize(compressed_size);
  return output;
}

std::string InteractionConversationArchiveService::DecompressStringZstd(
    const std::string& input) const {
  const unsigned long long expected_size =
      ZSTD_getFrameContentSize(input.data(), input.size());
  if (expected_size == ZSTD_CONTENTSIZE_ERROR ||
      expected_size == ZSTD_CONTENTSIZE_UNKNOWN) {
    throw std::runtime_error("failed to determine interaction archive size");
  }
  std::string output(static_cast<std::size_t>(expected_size), '\0');
  const std::size_t actual_size = ZSTD_decompress(
      output.data(), output.size(), input.data(), input.size());
  if (ZSTD_isError(actual_size) != 0) {
    throw std::runtime_error(
        "failed to decompress interaction archive: " +
        std::string(ZSTD_getErrorName(actual_size)));
  }
  output.resize(actual_size);
  return output;
}

std::string InteractionConversationArchiveService::ReadBinaryFile(
    const std::filesystem::path& path) const {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open archive file");
  }
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

}  // namespace naim::controller
