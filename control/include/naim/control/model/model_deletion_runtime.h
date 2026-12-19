#pragma once

#include <filesystem>
#include <functional>
#include <system_error>
#include <thread>
#include <utility>

namespace naim::controller {

// How the model library runs a deletion on the Controller host. A test gives
// its own functions.
struct ModelDeletionRuntime {
  std::function<void(std::function<void()>)> start = [](std::function<void()> work) {
    std::thread(std::move(work)).detach();
  };
  // Removes one file or one empty folder.
  std::function<void(const std::filesystem::path&, std::error_code&)> remove =
      [](const std::filesystem::path& path, std::error_code& error) {
        std::filesystem::remove(path, error);
      };
};

}  // namespace naim::controller
