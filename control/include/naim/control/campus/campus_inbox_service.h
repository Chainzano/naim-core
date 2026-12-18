#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/campus/campus_office_client.h"

namespace naim::controller {

// The bulk actions of the campus inbox. The controller sends each decision
// or answer to the office of its plane and reports the result of each item.
// A refused request throws CampusRequestError.
class CampusInboxService final {
 public:
  static constexpr std::size_t kMaxItems = 200;
  static constexpr std::size_t kMaxTextChars = 20000;

  explicit CampusInboxService(const ICampusOfficeClient& offices);

  // body: {"decision": "approve" | "reject", "items": [{"plane", "id"}],
  // "rule": {"tool", "arguments"}}. To approve more than one item, each item
  // must be in `inbox` with normal risk, or match `rule`, and the rule must be
  // in office.policies.dangerous.allow of its plane.
  nlohmann::json Decide(const nlohmann::json& body, const nlohmann::json& inbox) const;
  // body: {"text", "items": [{"plane", "id"}]}; the ids are goal ids.
  nlohmann::json Answer(const nlohmann::json& body) const;

  // True when `rule` ({"tool", "arguments"}) matches an action approval of the inbox.
  static bool RuleMatches(const nlohmann::json& rule, const nlohmann::json& item);
  // True when office.policies.dangerous.allow of `office` holds `rule`.
  static bool PolicyHasRule(const nlohmann::json& office, const nlohmann::json& rule);

 private:
  struct Item {
    std::string plane;
    std::string id;
  };

  static std::vector<Item> ParseItems(const nlohmann::json& body);
  static std::string ArgumentText(const nlohmann::json& value);
  static const nlohmann::json* FindApproval(const nlohmann::json& inbox, const Item& item);
  // The reason why a group signature must not sign `item`, or "".
  std::string RefusalReason(const nlohmann::json& inbox, const Item& item,
                            const nlohmann::json& rule) const;
  nlohmann::json Send(const std::vector<Item>& items, const std::string& suffix_prefix,
                      const std::string& suffix_end, const nlohmann::json& payload) const;

  const ICampusOfficeClient& offices_;
};

}  // namespace naim::controller
