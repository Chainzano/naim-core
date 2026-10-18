#pragma once

#include "app/hostd_training_artifact_publication.h"
#include <functional>

namespace naim::hostd {

struct TrainingWorkspaceReleaseIO {
  std::function<nlohmann::json()> inspect_containers;
  std::function<void(const std::string &)> remove_container;
  std::function<void()> verify_outputs;
  TrainingFilePublisher publish;
};

// The assignment service supplies the private path context. The controller
// supplies a recorded retirement plan, never a browser-selected host path.
nlohmann::json ReleaseTrainingWorkspace(const nlohmann::json &payload,
                                        const TrainingWorkspaceReleaseIO &io);

} // namespace naim::hostd
