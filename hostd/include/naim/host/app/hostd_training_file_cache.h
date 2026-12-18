#pragma once
#include "naim/host/app/hostd_training_artifact_publication.h"

namespace naim::hostd {
// Cache only verified immutable input bytes. Assignment views pin files with
// hard links and are mounted read-only by the runtime command builder.
void AcquireTrainingCachedFiles(
    const nlohmann::json &job, const std::string &source_node,
    const std::vector<naim::storage::BatchFile> &files,
    const TrainingFileAcquirer &acquire, const TrainingBatchAcquirer &batch,
    const std::function<bool()> &may_continue = {},
    const std::function<void(std::uintmax_t, std::uintmax_t)> &on_wait = {});
nlohmann::json TrimTrainingFileCache(const nlohmann::json &payload,
                                     const std::function<bool()> &may_continue);
nlohmann::json TrainingFileCacheUsage(const std::string &storage_root);
} // namespace naim::hostd
