#pragma once

#include <filesystem>
#include <functional>
#include <system_error>

namespace naim::controller {

// How the model library runs a deletion on the Controller host. A test
// overrides the functions.
class ModelDeletionRuntime {
 public:
  virtual ~ModelDeletionRuntime() = default;

  // Runs the work in the background.
  virtual void Start(std::function<void()> work) const;
  // Removes one file or one empty folder.
  virtual void Remove(const std::filesystem::path& path, std::error_code& error) const;
};

}  // namespace naim::controller
