#pragma once
#include "naim/security/crypto_utils.h"
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace naim::hostd {
inline std::filesystem::path
WriteTrainingCredentialFile(const std::string &envelope,
                            const std::string &private_key_path,
                            const std::string &state_root, int assignment_id) {
  namespace fs = std::filesystem;
  std::ifstream key_file(private_key_path);
  std::string key;
  key_file >> key;
  if (key.empty())
    throw std::runtime_error("The node signing key is unavailable.");
  const auto secret =
      naim::OpenSealedWithSigningPrivateKeyBase64(envelope, key);
  const auto profile = nlohmann::json::parse(secret);
  if (!profile.is_object() || !profile.contains("credentials") ||
      !profile.at("credentials").is_object())
    throw std::runtime_error("The Training credential envelope is invalid.");
  const auto directory = fs::path(state_root) / "training-credentials";
  if (!directory.is_absolute() || fs::is_symlink(directory))
    throw std::runtime_error(
        "Training credentials need a private absolute state directory.");
  fs::create_directories(directory);
  fs::permissions(directory, fs::perms::owner_all, fs::perm_options::replace);
  const auto path = directory / (std::to_string(assignment_id) + ".json");
  if (fs::is_symlink(path))
    throw std::runtime_error("A Training credential file must not be a link.");
  std::ofstream output(path, std::ios::trunc);
  if (!output)
    throw std::runtime_error(
        "The private Training credential file could not be created.");
  fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write,
                  fs::perm_options::replace);
  output << secret;
  output.close();
  if (!output) {
    fs::remove(path);
    throw std::runtime_error(
        "The private Training credential file could not be saved.");
  }
  return path;
}
} // namespace naim::hostd
