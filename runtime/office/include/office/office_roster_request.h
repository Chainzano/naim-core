#pragma once

#include <cstddef>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::office {

// The body of a roster call of the office API: a new agent or a change of an
// agent. `text` is the free text of the operator about the agent (as an
// `office.agents` entry), `role` the role of a new agent (empty: universal),
// and `overrides` an object of the client (name, appearance, home room...)
// that the office keeps and gives back with the agent.
class OfficeRosterRequest final {
 public:
  static constexpr std::size_t kMaxTextBytes = 2000;
  static constexpr std::size_t kMaxRoleBytes = 48;
  static constexpr std::size_t kMaxOverridesBytes = 4096;

  // A new agent: `text` is required. Throws std::invalid_argument.
  static OfficeRosterRequest ForNewAgent(const nlohmann::json& body);
  // A change of an agent: `text`, `overrides` or both. Throws
  // std::invalid_argument.
  static OfficeRosterRequest ForChange(const nlohmann::json& body);

  // The trimmed text, when the body has one.
  const std::optional<std::string>& text() const;
  // The role of a new agent; empty for a universal agent.
  const std::string& role() const;
  // True when the body has `overrides`; then overrides() is an object or
  // null (null clears the overrides).
  bool has_overrides() const;
  const nlohmann::json& overrides() const;

 private:
  explicit OfficeRosterRequest(const nlohmann::json& body);
  static std::string Trim(const std::string& text);

  std::optional<std::string> text_;
  std::string role_;
  bool has_overrides_ = false;
  nlohmann::json overrides_;
};

}  // namespace naim::office
