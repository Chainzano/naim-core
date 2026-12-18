#pragma once

#include "naim/storage/file_batch.h"
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <vector>

namespace naim::hostd {

using TrainingFilePublisher = std::function<void(
    const std::filesystem::path &source, const std::string &relative_target,
    const std::string &sha256, std::uintmax_t size)>;
using TrainingFileAcquirer = std::function<void(
    const std::string &source_node, const std::filesystem::path &source,
    const std::filesystem::path &target, const std::string &sha256)>;

struct TrainingStorageFile {
  std::string relative_path;
  std::string sha256;
  std::uintmax_t size_bytes;
};
using TrainingBatchPublisher =
    std::function<void(const std::vector<naim::storage::BatchFile> &)>;
using TrainingBatchAcquirer = std::function<void(
    const std::string &, const std::vector<naim::storage::BatchFile> &)>;

using TrainingStorageVerifier =
    std::function<void(const std::vector<TrainingStorageFile> &files)>;

// Publish measured files directly. The callback supplies the existing ticketed
// transport or same-node storage operation; this function selects no model
// policy.
void PublishTrainingArtifactFiles(const nlohmann::json &job,
                                  const std::string &target_node,
                                  nlohmann::json &report,
                                  const TrainingFilePublisher &publish,
                                  const TrainingStorageVerifier &verify = {},
                                  const TrainingBatchPublisher &batch = {});

// The worker creates canonical files in its own storage namespace. No payload
// copy is allowed: an unsupported hard link must fail the publication.
void PublishTrainingFileLocally(
    const nlohmann::json &job, const std::filesystem::path &source,
    const std::string &relative_target, const std::string &sha256,
    std::uintmax_t size,
    const std::function<void(std::uintmax_t)> &progress = {});

// Acquire pinned manifests first; keep file lists out of controller messages.
void MaterializeTrainingArtifactFiles(
    nlohmann::json &job, const std::string &node_name,
    const TrainingFileAcquirer &acquire,
    const TrainingBatchAcquirer &batch = {},
    const std::function<bool()> &may_continue = {},
    const std::function<void(std::uintmax_t, std::uintmax_t)> &on_wait = {});
void PrepareNativeTrainingArtifactView(
    nlohmann::json &job, const std::function<bool()> &may_continue);

} // namespace naim::hostd
