#pragma once

#include <string>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The kinds of the model library jobs. All kinds are in one table. A kind that
// this release does not know keeps its name and never acts as a download.
class ModelLibraryJobKind final {
 public:
  static constexpr const char* kDownload = "download";
  static constexpr const char* kQuantization = "quantization";
  static constexpr const char* kDeletion = "deletion";

  static std::string Of(const naim::ModelLibraryDownloadJobRecord& job);
  static bool IsDownload(const naim::ModelLibraryDownloadJobRecord& job);
  static bool IsQuantization(const naim::ModelLibraryDownloadJobRecord& job);
  static bool IsDeletion(const naim::ModelLibraryDownloadJobRecord& job);
  // A download or a quantization: its target paths are files that it makes.
  static bool MakesFiles(const naim::ModelLibraryDownloadJobRecord& job);
};

}  // namespace naim::controller
