#include "naim/control/host/release_images.h"

#include <algorithm>
#include <stdexcept>

#include "naim/core/node_program.h"

namespace naim::controller {
namespace {

constexpr std::string_view kKnowledgeRuntime = "knowledge-runtime";

}  // namespace

ReleaseImages::ReleaseImages(const nlohmann::json& manifest) {
  if (!manifest.is_object()) {
    throw std::invalid_argument("release manifest must be a JSON object");
  }
  if (!manifest.contains("tag") || !manifest.at("tag").is_string()) {
    throw std::invalid_argument("release manifest is missing string field 'tag'");
  }
  if (!manifest.contains("images") || !manifest.at("images").is_object()) {
    throw std::invalid_argument("release manifest is missing object field 'images'");
  }
  if (manifest.contains("gpu_backend") && !manifest.at("gpu_backend").is_string()) {
    throw std::invalid_argument("release manifest field 'gpu_backend' must be a string");
  }
  tag_ = manifest.at("tag").get<std::string>();
  gpu_backend_ = manifest.value("gpu_backend", std::string("cuda"));
  for (const auto& [name, image] : manifest.at("images").items()) {
    // A manifest can have images that are not for nodes, for example web-ui.
    if (name != kKnowledgeRuntime && !name.starts_with(NodeProgram::kHostd) &&
        !name.starts_with(NodeProgram::kNaimCli)) {
      continue;
    }
    if (!image.is_string() || image.get_ref<const std::string&>().empty()) {
      throw std::invalid_argument("release manifest field 'images." + name +
                                  "' must be the name of an image");
    }
    images_[name] = image.get<std::string>();
  }
  if (!UpdatesNodes() && !KnowledgeRuntime()) {
    throw std::invalid_argument(
        "release manifest field 'images' needs 'naim-cli', 'hostd' or 'knowledge-runtime'");
  }
}

bool ReleaseImages::UpdatesNodes() const {
  return std::ranges::any_of(images_, [](const auto& item) { return item.first != kKnowledgeRuntime; });
}

std::optional<std::string> ReleaseImages::KnowledgeRuntime() const {
  return Find(std::string(kKnowledgeRuntime));
}

std::optional<std::string> ReleaseImages::ForNode(const std::string_view program,
                                                  const std::string& gpu_backend) const {
  const std::string name(program);
  return Find(gpu_backend == gpu_backend_ ? name : name + "-" + gpu_backend);
}

std::optional<std::string> ReleaseImages::Find(const std::string& name) const {
  const auto found = images_.find(name);
  return found == images_.end() ? std::nullopt : std::optional(found->second);
}

}  // namespace naim::controller
