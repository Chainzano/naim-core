#pragma once

#include <filesystem>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace naim::hostd {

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
