#include "naim/control/model/model_library_job_kind.h"

#include <algorithm>
#include <cctype>

namespace naim::controller {

std::string ModelLibraryJobKind::Of(const naim::ModelLibraryDownloadJobRecord& job) {
  std::string kind = job.job_kind;
  std::erase_if(kind, [](unsigned char letter) { return std::isspace(letter); });
  std::ranges::transform(kind, kind.begin(),
                         [](unsigned char letter) { return std::tolower(letter); });
  return kind;
}

bool ModelLibraryJobKind::IsDownload(const naim::ModelLibraryDownloadJobRecord& job) {
  return Of(job) == kDownload;
}

bool ModelLibraryJobKind::IsQuantization(const naim::ModelLibraryDownloadJobRecord& job) {
  return Of(job) == kQuantization;
}

bool ModelLibraryJobKind::IsDeletion(const naim::ModelLibraryDownloadJobRecord& job) {
  return Of(job) == kDeletion;
}

bool ModelLibraryJobKind::MakesFiles(const naim::ModelLibraryDownloadJobRecord& job) {
  return IsDownload(job) || IsQuantization(job);
}

}  // namespace naim::controller
