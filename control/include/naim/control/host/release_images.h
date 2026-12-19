#pragma once

#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace naim::controller {

// The images of a release manifest that the control node gives to nodes:
// "naim-cli" and "hostd" for the program of a node (naim::NodeProgram), and
// "knowledge-runtime" for the Knowledge Vaults. Each one is optional; a
// manifest has at least one.
class ReleaseImages final {
 public:
  // Throws std::invalid_argument for a manifest without its required fields.
  explicit ReleaseImages(const nlohmann::json& manifest);

  const std::string& tag() const { return tag_; }
  const std::string& gpu_backend() const { return gpu_backend_; }

  // The manifest has an image for nodes.
  bool UpdatesNodes() const;
  std::optional<std::string> KnowledgeRuntime() const;
  // Each GPU backend has its own build. The image with the name of the program
  // is the build of the backend of the release (gpu_backend, default cuda).
  // Another backend has the image <program>-<backend>.
  std::optional<std::string> ForNode(std::string_view program,
                                     const std::string& gpu_backend) const;

 private:
  std::optional<std::string> Find(const std::string& name) const;

  std::string tag_;
  std::string gpu_backend_;
  std::map<std::string, std::string> images_;
};

}  // namespace naim::controller
