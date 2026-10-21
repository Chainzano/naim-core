#pragma once

#include "app/hostd_training_artifact_publication.h"
#include <functional>
#include <istream>

namespace naim::hostd {

struct TrainingFileReleaseIO {
  std::string supervisor_container_id;
  std::function<nlohmann::json()> inspect_containers;
  std::function<void(const std::string &)> remove_container;
  std::function<void()> verify_outputs;
  TrainingFilePublisher publish;
};

// Use kernel mount records, not a hostname or a caller-supplied Docker label.
std::string TrainingSupervisorContainerId(std::istream &mountinfo);

// The assignment service supplies the private path context. The controller
// supplies a recorded retirement plan, never a browser-selected host path.
nlohmann::json CleanupTrainingArtifactFiles(const nlohmann::json &payload,
                                            const TrainingFileReleaseIO &io);

nlohmann::json ReleaseTrainingWorkspace(const nlohmann::json &payload,
                                        const TrainingFileReleaseIO &io);

} // namespace naim::hostd
