#include "naim/control/telemetry/telemetry_persistence_repository.h"

#include <algorithm>
#include <limits>

#include "naim/state/sqlite_statement.h"
#include "naim/control/telemetry/telemetry_sqlite_connection.h"

namespace naim::controller {

void TelemetryPersistenceRepository::Configure(
    TelemetryPersistenceState& state,
    const std::string& db_path,
    const std::size_t retention_capacity,
    const std::size_t hot_history_capacity,
    const FrameConsumer& consume_frame) const {
  state.enabled = false;
  state.db_path = db_path;
  state.retention_capacity = std::max<std::size_t>(1, retention_capacity);
  try {
    state.loaded_frames_total +=
        LoadRecentFramesPerNode(db_path, hot_history_capacity, consume_frame);
    state.enabled = true;
    state.last_error.clear();
  } catch (const std::exception& error) {
    state.error_count += 1;
    state.last_error = error.what();
  }
}

void TelemetryPersistenceRepository::PersistFrame(
    TelemetryPersistenceState& state,
    const naim::HostTelemetryFrame& frame) const {
  if (!state.enabled || state.db_path.empty()) {
    return;
  }
  try {
    TelemetrySqliteConnection connection(state.db_path);
    schema_.Ensure(connection.get());
    {
      naim::SqliteStatement statement(
          connection.get(),
          "INSERT INTO telemetry_ring_buffer("
          "sequence, node_name, plane_name, schema_version, sampled_at, frame_json) "
          "VALUES(?, ?, ?, ?, ?, ?) "
          "ON CONFLICT(sequence) DO UPDATE SET "
          "node_name=excluded.node_name,"
          "plane_name=excluded.plane_name,"
          "schema_version=excluded.schema_version,"
          "sampled_at=excluded.sampled_at,"
          "frame_json=excluded.frame_json");
      statement.BindInt64(1, SafeSequenceForSqlite(frame.sequence));
      statement.BindText(2, frame.node_name);
      statement.BindText(3, frame.plane_name);
      statement.BindText(4, frame.schema_version);
      statement.BindText(5, frame.sampled_at);
      statement.BindText(6, naim::SerializeHostTelemetryFrameJson(frame));
      statement.StepDone();
    }
    {
      naim::SqliteStatement prune(
          connection.get(),
          "DELETE FROM telemetry_ring_buffer "
          "WHERE sequence <= ("
          "SELECT sequence FROM telemetry_ring_buffer "
          "ORDER BY sequence DESC LIMIT 1 OFFSET ?)");
      prune.BindInt64(1, static_cast<std::int64_t>(state.retention_capacity));
      prune.StepDone();
      const int changed = sqlite3_changes(connection.get());
      if (changed > 0) {
        state.pruned_frames_total += static_cast<std::uint64_t>(changed);
      }
    }
    state.persisted_frames_total += 1;
    state.last_error.clear();
  } catch (const std::exception& error) {
    state.error_count += 1;
    state.last_error = error.what();
  }
}

std::size_t TelemetryPersistenceRepository::LoadRecentFramesPerNode(
    const std::string& db_path,
    const std::size_t hot_history_capacity,
    const FrameConsumer& consume_frame) const {
  TelemetrySqliteConnection connection(db_path);
  schema_.Ensure(connection.get());
  naim::SqliteStatement node_statement(
      connection.get(),
      "SELECT DISTINCT node_name FROM telemetry_ring_buffer ORDER BY node_name");
  std::size_t loaded_frames = 0;
  while (node_statement.StepRow()) {
    const unsigned char* node_text = sqlite3_column_text(node_statement.raw(), 0);
    if (node_text == nullptr) {
      continue;
    }
    const std::string node_name(reinterpret_cast<const char*>(node_text));
    naim::SqliteStatement frame_statement(
        connection.get(),
        "SELECT frame_json FROM ("
        "SELECT sequence, frame_json FROM telemetry_ring_buffer "
        "WHERE node_name = ? ORDER BY sequence DESC LIMIT ?) "
        "ORDER BY sequence ASC");
    frame_statement.BindText(1, node_name);
    frame_statement.BindInt64(
        2,
        static_cast<std::int64_t>(std::max<std::size_t>(1, hot_history_capacity)));
    while (frame_statement.StepRow()) {
      const unsigned char* frame_text = sqlite3_column_text(frame_statement.raw(), 0);
      if (frame_text == nullptr) {
        continue;
      }
      consume_frame(naim::DeserializeHostTelemetryFrameJson(
          reinterpret_cast<const char*>(frame_text)));
      ++loaded_frames;
    }
  }
  return loaded_frames;
}

nlohmann::json TelemetryPersistenceRepository::BuildStatus(
    const TelemetryPersistenceState& state) const {
  return status_builder_.Build(state);
}

std::int64_t TelemetryPersistenceRepository::SafeSequenceForSqlite(
    const std::uint64_t sequence) const {
  return static_cast<std::int64_t>(std::min<std::uint64_t>(
      sequence,
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())));
}

}  // namespace naim::controller
