#pragma once

#include <filesystem>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace naim::hostd {

// The assignment service sets this context from the worker configuration.
// Values in an incoming assignment must not supply the trust boundary.
class TrainingPaths {
public:
  explicit TrainingPaths(const nlohmann::json &context)
      : storage_(Canonical(context.at("storage_root").get<std::string>())),
        state_(Canonical(context.at("state_root").get<std::string>())) {
    const auto key = context.value("private_key_path", std::string{});
    if (!key.empty())
      key_ = Canonical(key);
  }

  void ValidateOutput(const std::filesystem::path &path) const {
    const auto output = Canonical(path);
    if (output == storage_ || !Within(output, storage_))
      throw std::runtime_error(
          "Training output must be a directory inside the node storage root.");
    ValidateMount(output);
  }

  void ValidateMount(const std::filesystem::path &path) const {
    const auto mount = Canonical(path);
    const auto credentials = Canonical(state_ / "training-credentials");
    const auto receipts = Canonical(state_ / "training-gpu-receipts");
    if (Within(receipts, mount) || Within(mount, receipts) ||
        Within(state_, mount) || Within(credentials, mount) ||
        Within(mount, credentials) || (!key_.empty() && Within(key_, mount)) ||
        (Within(mount, state_) && !Within(mount, storage_)))
      throw std::runtime_error(
          "Training must not access the worker private state directory.");
  }

  std::filesystem::path
  StorageRelative(const std::filesystem::path &path) const {
    ValidateOutput(path);
    return Canonical(path).lexically_relative(storage_);
  }

private:
  static std::filesystem::path Canonical(const std::filesystem::path &path) {
    if (path.empty())
      throw std::runtime_error("A Training path is empty.");
    const auto result =
        std::filesystem::weakly_canonical(std::filesystem::absolute(path));
    if (result == result.root_path())
      throw std::runtime_error("Training must not access the host root.");
    return result;
  }

  static bool Within(const std::filesystem::path &path,
                     const std::filesystem::path &root) {
    const auto relative = path.lexically_relative(root);
    return !relative.empty() && !relative.is_absolute() &&
           *relative.begin() != "..";
  }

  std::filesystem::path storage_, state_, key_;
};

} // namespace naim::hostd
