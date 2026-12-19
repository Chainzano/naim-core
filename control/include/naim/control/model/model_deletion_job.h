#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The record of one model deletion. It uses the columns of the job table:
// `target_paths` has the paths of the model, `source_urls` the files that the
// job deletes, and `retained_output_paths` the files that a failed job left.
// The Controller does not know the files of a model on a node.
class ModelDeletionJob final {
 public:
  using Record = naim::ModelLibraryDownloadJobRecord;

  // The path that the request named.
  static std::string ItemPath(const Record& job);
  static bool IsActive(const Record& job);
  // The paths that a download or a quantization reads or writes.
  static std::vector<std::string> PathsOf(const Record& job);
  static void Complete(Record& job, const std::string& now);
  // `remaining` has the files of the job that still exist.
  static void Fail(Record& job, const std::string& reason,
                   const std::vector<std::string>& remaining, const std::string& now);
  static std::vector<std::string> DeletedFiles(const Record& job);
  // The fields that only a deletion has in the answer of the API.
  static void Describe(const Record& job, nlohmann::json& payload);
};

}  // namespace naim::controller
