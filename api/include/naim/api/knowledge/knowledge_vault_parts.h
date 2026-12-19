#pragma once

#include <span>
#include <string_view>

namespace naim::controller {

// The parts of the Knowledge Vault service that the controller forwards. A part is the first
// segment of the path after /knowledge-vault.
class KnowledgeVaultParts final {
 public:
  // The parts behind /api/v1/knowledge-vault. A longer segment with the same start is also open.
  static std::span<const std::string_view> Controller();
  // The parts behind the path of a plane. The segment must be equal.
  static std::span<const std::string_view> Plane();

  // `path` is the path in the Knowledge Vault service.
  static bool IsOpenForController(std::string_view path);
  static bool IsOpenForPlane(std::string_view path);
};

}  // namespace naim::controller
