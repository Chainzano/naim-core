#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "naim/settings/hugging_face_settings.h"

namespace naim {

struct HuggingFaceDownloadPlan {
  std::string repo_id;
  std::string revision;
  std::string relative_path;
  std::filesystem::path local_directory;
};

inline bool IsHuggingFaceResolveUrl(const std::string& source_url) {
  constexpr std::string_view kPrefix = "https://huggingface.co/";
  if (!source_url.starts_with(kPrefix)) {
    return false;
  }
  const auto path_end = source_url.find_first_of("?#");
  const std::string_view path(
      source_url.data(),
      path_end == std::string::npos ? source_url.size() : path_end);
  return path.find("/resolve/") != std::string_view::npos;
}

// Transports of a Model Library download from Hugging Face.
// "xet": the Hugging Face client. It cannot continue a stopped download.
// "http": curl. It continues a stopped download from its partial file.
inline constexpr std::string_view kHuggingFaceXetTransport = "xet";
inline constexpr std::string_view kHuggingFaceHttpTransport = "http";

inline bool IsModelDownloadTransport(std::string_view transport) {
  return transport == kHuggingFaceXetTransport ||
         transport == kHuggingFaceHttpTransport;
}

inline std::optional<HuggingFaceDownloadPlan> BuildHuggingFaceDownloadPlan(
    const std::string& source_url,
    const std::filesystem::path& target_path) {
  constexpr std::string_view kPrefix = "https://huggingface.co/";
  if (!IsHuggingFaceResolveUrl(source_url)) {
    return std::nullopt;
  }

  std::string path = source_url.substr(kPrefix.size());
  if (const auto suffix = path.find_first_of("?#"); suffix != std::string::npos) {
    path.resize(suffix);
  }

  std::vector<std::string> parts;
  std::size_t offset = 0;
  while (offset <= path.size()) {
    const auto separator = path.find('/', offset);
    const std::string part = path.substr(offset, separator - offset);
    if (part.empty() || part == "." || part == "..") {
      return std::nullopt;
    }
    parts.push_back(part);
    if (separator == std::string::npos) {
      break;
    }
    offset = separator + 1;
  }
  if (parts.size() < 5 || parts[2] != "resolve") {
    return std::nullopt;
  }

  std::filesystem::path relative_path;
  for (std::size_t index = 4; index < parts.size(); ++index) {
    relative_path /= parts[index];
  }
  if (relative_path.empty()) {
    return std::nullopt;
  }

  std::filesystem::path local_directory = target_path;
  auto target_component = target_path.end();
  auto relative_component = relative_path.end();
  while (relative_component != relative_path.begin()) {
    --relative_component;
    if (target_component == target_path.begin()) {
      return std::nullopt;
    }
    --target_component;
    if (*target_component != *relative_component) {
      return std::nullopt;
    }
    local_directory = local_directory.parent_path();
  }
  if (local_directory.empty()) {
    return std::nullopt;
  }

  return HuggingFaceDownloadPlan{
      .repo_id = parts[0] + "/" + parts[1],
      .revision = parts[3],
      .relative_path = relative_path.generic_string(),
      .local_directory = local_directory,
  };
}

inline std::optional<std::filesystem::path> FindHuggingFaceCli(
    const HuggingFaceSettings& settings) {
  std::vector<std::filesystem::path> candidates;
  if (!settings.cli.empty()) {
    candidates.emplace_back(settings.cli);
  }
  candidates.emplace_back("/opt/naim/huggingface/bin/hf");
  candidates.emplace_back("/usr/local/bin/hf");
  candidates.emplace_back("/usr/bin/hf");

  std::error_code error;
  for (const auto& candidate : candidates) {
    if (!std::filesystem::is_regular_file(candidate, error) || error) {
      error.clear();
      continue;
    }
    const auto permissions = std::filesystem::status(candidate, error).permissions();
    if (!error &&
        (permissions & (std::filesystem::perms::owner_exec |
                        std::filesystem::perms::group_exec |
                        std::filesystem::perms::others_exec)) !=
            std::filesystem::perms::none) {
      return candidate;
    }
    error.clear();
  }
  return std::nullopt;
}

// The start of a command of `hf`. The program gets the account of these settings,
// not the one of this process.
inline std::vector<std::string> HuggingFaceCliCommand(
    const HuggingFaceSettings& settings,
    const std::filesystem::path& cli_path) {
  if (settings.home.empty()) {
    return {"/usr/bin/env", "-u", "HF_HOME", cli_path.string()};
  }
  return {"/usr/bin/env", "HF_HOME=" + settings.home, cli_path.string()};
}

inline std::vector<std::string> BuildHuggingFaceCliArguments(
    const HuggingFaceSettings& settings,
    const std::filesystem::path& cli_path,
    const HuggingFaceDownloadPlan& plan) {
  auto command = HuggingFaceCliCommand(settings, cli_path);
  command.insert(
      command.end(),
      {"download", plan.repo_id, plan.relative_path, "--revision", plan.revision, "--local-dir",
       plan.local_directory.string(), "--quiet"});
  return command;
}

}  // namespace naim
