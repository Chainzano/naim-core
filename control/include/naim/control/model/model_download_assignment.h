#pragma once

#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// What the reports of a node about the assignment "model-library-download" do
// to its download job.
class ModelDownloadAssignment final {
 public:
  explicit ModelDownloadAssignment(naim::ControllerStore& store);

  // False when the job is gone or the operator stopped it.
  bool MayContinue(const naim::HostAssignment& assignment) const;
  void RecordProgress(const naim::HostAssignment& assignment, const nlohmann::json& progress) const;
  void Complete(const naim::HostAssignment& assignment) const;
  // A stopped download keeps its partial files and can be resumed.
  void Fail(const naim::HostAssignment& assignment, const std::string& message) const;

 private:
  using Job = naim::ModelLibraryDownloadJobRecord;

  void Update(const naim::HostAssignment& assignment,
              const std::function<void(Job&)>& change) const;

  naim::ControllerStore& store_;
};

}  // namespace naim::controller
