#include "naim/control/model/model_library_metadata.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include <map>
#include <stdexcept>
namespace naim::controller {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
ModelLibraryMetadata::ModelLibraryMetadata(const std::string &database) {
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(database.c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("Model metadata storage is unavailable.");
  }
  db_.reset(raw);
  sqlite3_busy_timeout(raw, 10000);
  naim::sqlite_store_support::Exec(
      raw, "CREATE TABLE IF NOT EXISTS model_library_metadata("
           "model_id TEXT PRIMARY KEY,metadata_json TEXT NOT NULL,revision "
           "INTEGER NOT NULL DEFAULT 1)");
}
void ModelLibraryMetadata::Apply(Json &items) {
  std::map<std::string, std::pair<Json, int>> saved;
  Statement q(
      db_.get(),
      "SELECT model_id,metadata_json,revision FROM model_library_metadata");
  while (q.StepRow())
    saved.emplace(
        naim::sqlite_store_support::ToColumnText(q.raw(), 0),
        std::make_pair(
            Json::parse(naim::sqlite_store_support::ToColumnText(q.raw(), 1)),
            sqlite3_column_int(q.raw(), 2)));
  for (auto &item : items) {
    const auto location = item.at("path").get<std::string>() + "\n" +
                          (item.value("node_name", Json()).is_string()
                               ? item.at("node_name").get<std::string>()
                               : "");
    const auto sha = item.value("sha256", std::string{});
    const auto id =
        "model-" + (sha.empty() ? naim::ComputeSha256Hex(location) : sha);
    item["id"] = id;
    item["metadata_revision"] = 0;
    if (const auto found = saved.find(id); found != saved.end()) {
      item["metadata"] = found->second.first;
      item["metadata_revision"] = found->second.second;
      if (item.at("metadata").contains("name"))
        item["name"] = item.at("metadata").at("name");
    } else
      item["metadata"] = Json::object();
  }
}
Json ModelLibraryMetadata::Update(const std::string &id, int revision,
                                  const Json &metadata) {
  if (!id.starts_with("model-") || revision < 0 || !metadata.is_object() ||
      metadata.empty())
    throw std::invalid_argument(
        "Select a model and its current metadata revision.");
  for (const auto &[field, value] : metadata.items()) {
    if (field == "tags") {
      if (!value.is_array() || value.size() > 32)
        throw std::invalid_argument("Use at most 32 model tags.");
      for (const auto &tag : value)
        if (!tag.is_string() || tag.get<std::string>().empty() ||
            tag.get<std::string>().size() > 100)
          throw std::invalid_argument(
              "Use nonempty model tags of at most 100 bytes.");
    } else if (field == "name" || field == "description") {
      if (!value.is_string() ||
          value.get<std::string>().size() > (field == "name" ? 200 : 4000) ||
          (field == "name" && value.get<std::string>().empty()))
        throw std::invalid_argument("Use a model name up to 200 bytes and "
                                    "description up to 4000 bytes.");
    } else
      throw std::invalid_argument("Only name, description and tags can be "
                                  "changed. Weights are immutable versions.");
  }
  Statement q(
      db_.get(),
      "INSERT INTO model_library_metadata(model_id,metadata_json,revision) "
      "SELECT ?1,?2,1 WHERE ?3=0 ON CONFLICT(model_id) DO UPDATE SET "
      "metadata_json=excluded.metadata_json,revision=model_library_metadata."
      "revision+1 WHERE model_library_metadata.revision=?3");
  // UPDATE needs a separate branch: the INSERT SELECT guard is false for
  // existing revisions.
  if (revision) {
    Statement update(db_.get(), "UPDATE model_library_metadata SET "
                                "metadata_json=?2,revision=revision+1 WHERE "
                                "model_id=?1 AND revision=?3");
    update.BindText(1, id);
    update.BindText(2, metadata.dump());
    update.BindInt(3, revision);
    update.StepDone();
  } else {
    q.BindText(1, id);
    q.BindText(2, metadata.dump());
    q.BindInt(3, revision);
    q.StepDone();
  }
  if (sqlite3_changes(db_.get()) != 1)
    throw std::invalid_argument(
        "Model metadata changed. Reload before saving.");
  return {{"model_id", id}, {"metadata", metadata}, {"revision", revision + 1}};
}
} // namespace naim::controller
