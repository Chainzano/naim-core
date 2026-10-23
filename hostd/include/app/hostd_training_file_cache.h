#pragma once
#include "app/hostd_training_artifact_publication.h"

namespace naim::hostd {
// Cache only verified immutable input bytes. Assignment views pin files with
// hard links and are mounted read-only by the runtime command builder.
void AcquireTrainingCachedFiles(
    const nlohmann::json &job, const std::string &source_node,
    const std::vector<naim::storage::BatchFile> &files,
    const TrainingFileAcquirer &acquire, const TrainingBatchAcquirer &batch);
nlohmann::json TrainingFileCacheUsage(const std::string &storage_root);
} // namespace naim::hostd
