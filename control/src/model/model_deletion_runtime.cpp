#include "naim/control/model/model_deletion_runtime.h"

#include <thread>
#include <utility>

namespace naim::controller {

void ModelDeletionRuntime::Start(std::function<void()> work) const {
  std::thread(std::move(work)).detach();
}

void ModelDeletionRuntime::Remove(const std::filesystem::path& path,
                                  std::error_code& error) const {
  std::filesystem::remove(path, error);
}

}  // namespace naim::controller
