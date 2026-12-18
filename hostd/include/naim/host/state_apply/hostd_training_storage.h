#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>

#include "naim/security/crypto_utils.h"

namespace naim::hostd {

// The runtime still checks every prepared file before model compute. The
// transfer archive is needed only when the prepared version is absent.
inline bool HasPreparedTrainingDataset(const std::filesystem::path &cache,
                                      const std::string &manifest_sha256) {
  const auto prepared = cache / "prepared";
  const auto marker = prepared / "dataset-version.json";
  if (!std::filesystem::exists(marker))
    return false;
  if (std::filesystem::is_symlink(prepared) ||
      std::filesystem::is_symlink(marker) ||
      !std::filesystem::is_regular_file(marker) ||
      naim::ComputeFileSha256Hex(marker.string()) != manifest_sha256)
    throw std::runtime_error(
        "The prepared dataset manifest differs from the selected version.");
  return true;
}

// Keep the same claimed attempt while external cleanup frees storage. This
// runs before GPU activation; normal control polling keeps Stop effective.
inline void WaitForTrainingStorageSpace(
    std::uintmax_t required, const std::function<std::uintmax_t()> &available,
    const std::function<bool()> &may_continue,
    const std::function<void(std::uintmax_t, std::uintmax_t)> &report,
    std::chrono::milliseconds interval = std::chrono::seconds(5)) {
  if (interval <= std::chrono::milliseconds::zero())
    throw std::invalid_argument("Use a positive storage check interval.");
  auto next_report = std::chrono::steady_clock::time_point::min();
  for (;;) {
    if (!may_continue())
      throw std::runtime_error("Training stopped while waiting for storage.");
    const auto free = available();
    if (free >= required)
      return;
    const auto now = std::chrono::steady_clock::now();
    if (now >= next_report) {
      report(free, required);
      next_report = now + std::chrono::seconds(30);
    }
    std::this_thread::sleep_for(interval);
  }
}

inline nlohmann::json ListTrainingStorage(const std::string &storage_root,
                                          const nlohmann::json &request) {
  namespace fs = std::filesystem;
  using Json = nlohmann::json;
  if (!fs::path(storage_root).is_absolute())
    throw std::invalid_argument("Configure an absolute storage directory.");
  const auto root = fs::canonical(storage_root);
  if (!root.is_absolute() || root == root.root_path())
    throw std::invalid_argument("Configure a dedicated storage directory.");
  const fs::path relative(request.value("relative_path", std::string{}));
  if (relative.is_absolute())
    throw std::invalid_argument("Choose a relative storage location.");
  for (const auto &part : relative)
    if (part == ".." || (part != "." && part.string().starts_with('.')))
      throw std::invalid_argument("Choose a visible location inside storage.");
  const auto directory = fs::canonical(root / relative);
  const auto contained = directory.lexically_relative(root);
  for (const auto &part : contained)
    if (part == "..")
      throw std::invalid_argument(
          "The storage location leaves its registered root.");
  if (!fs::is_directory(directory))
    throw std::invalid_argument("Choose a storage directory.");
  const auto cursor = request.value("cursor", std::string{});
  constexpr std::size_t limit = 200;
  std::map<std::string, fs::directory_entry> selected;
  std::size_t matched = 0, invalid_names = 0;
  for (const auto &entry : fs::directory_iterator(directory)) {
    const auto name = entry.path().filename().string();
    if (name.starts_with('.') || name <= cursor || entry.is_symlink())
      continue;
    if (!entry.is_directory() && !entry.is_regular_file())
      continue;
    try {
      (void)Json(name).dump();
    } catch (const Json::type_error &) {
      ++invalid_names;
      continue;
    }
    ++matched;
    selected.emplace(name, entry);
    if (selected.size() > limit)
      selected.erase(std::prev(selected.end()));
  }
  Json entries = Json::array();
  for (const auto &[name, entry] : selected) {
    const auto path = entry.path().lexically_relative(root).generic_string();
    entries.push_back(
        {{"name", name},
         {"relative_path", path},
         {"directory", entry.is_directory()},
         {"size_bytes",
          entry.is_regular_file() ? Json(entry.file_size()) : Json(nullptr)}});
  }
  return {{"path", directory.string()},
          {"relative_path", contained == "." ? "" : contained.generic_string()},
          {"entries", entries},
          {"more", matched > limit},
          {"next_cursor", selected.empty() ? "" : selected.rbegin()->first},
          {"omitted_invalid_names", invalid_names}};
}

} // namespace naim::hostd
