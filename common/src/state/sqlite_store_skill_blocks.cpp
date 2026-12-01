#include "naim/state/sqlite_store.h"

#include <sqlite3.h>

#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

namespace naim {

using sqlite_store_support::AsSqlite;
using sqlite_store_support::ToColumnText;

void ControllerStore::BlockSkillVersionForModel(const SkillModelBlockRecord& block) {
  SqliteStatement statement(AsSqlite(db_),
                            "INSERT INTO skill_model_blocks(model_plane, skill_id, version, reason) "
                            "VALUES(?1, ?2, ?3, ?4) "
                            "ON CONFLICT(model_plane, skill_id, version) DO NOTHING;");
  statement.BindText(1, block.model_plane);
  statement.BindText(2, block.skill_id);
  statement.BindInt(3, block.version);
  statement.BindText(4, block.reason);
  statement.StepDone();
}

std::vector<SkillModelBlockRecord> ControllerStore::LoadSkillModelBlocks(
    const std::optional<std::string>& model_plane,
    const std::optional<std::string>& skill_id) const {
  SqliteStatement statement(AsSqlite(db_),
                            "SELECT model_plane, skill_id, version, reason, created_at "
                            "FROM skill_model_blocks "
                            "WHERE (?1 = '' OR model_plane = ?1) AND (?2 = '' OR skill_id = ?2) "
                            "ORDER BY model_plane, skill_id, version;");
  statement.BindText(1, model_plane.value_or(""));
  statement.BindText(2, skill_id.value_or(""));
  std::vector<SkillModelBlockRecord> blocks;
  while (statement.StepRow()) {
    blocks.push_back({ToColumnText(statement.raw(), 0), ToColumnText(statement.raw(), 1),
                      sqlite3_column_int(statement.raw(), 2), ToColumnText(statement.raw(), 3),
                      ToColumnText(statement.raw(), 4)});
  }
  return blocks;
}

}  // namespace naim
