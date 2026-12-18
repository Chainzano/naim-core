#include "naim/control/campus/campus_inbox_service.h"

#include <algorithm>
#include <set>
#include <utility>

#include "naim/control/campus/campus_request_error.h"
#include "naim/control/office/plane_office_service.h"

namespace naim::controller {

using nlohmann::json;

CampusInboxService::CampusInboxService(const ICampusOfficeClient& offices) : offices_(offices) {}

std::string CampusInboxService::ArgumentText(const json& value) {
  return value.is_string() ? value.get<std::string>() : value.dump();
}

const json* CampusInboxService::FindApproval(const json& inbox, const Item& item) {
  for (const auto& entry : inbox) {
    if (entry.value("kind", std::string()) == "approval" &&
        entry.value("plane", std::string()) == item.plane &&
        entry.value("id", std::string()) == item.id) {
      return &entry;
    }
  }
  return nullptr;
}

std::vector<CampusInboxService::Item> CampusInboxService::ParseItems(const json& body) {
  const auto items = body.value("items", json());
  if (!items.is_array() || items.empty() || items.size() > kMaxItems) {
    throw CampusRequestError(400, "invalid_items",
                             "items must be an array of 1 to " + std::to_string(kMaxItems) +
                                 " entries");
  }
  std::vector<Item> result;
  std::set<std::pair<std::string, std::string>> seen;
  for (const auto& entry : items) {
    if (!entry.is_object() || !entry.contains("plane") || !entry.at("plane").is_string() ||
        !entry.contains("id") || !entry.at("id").is_string()) {
      throw CampusRequestError(400, "invalid_items", "each item needs a plane and an id");
    }
    Item item{entry.at("plane").get<std::string>(), entry.at("id").get<std::string>()};
    if (item.plane.empty() || item.id.empty() || !seen.insert({item.plane, item.id}).second) {
      throw CampusRequestError(400, "invalid_items", "items must be unique and not empty");
    }
    result.push_back(std::move(item));
  }
  return result;
}

bool CampusInboxService::RuleMatches(const json& rule, const json& item) {
  if (!rule.is_object() || item.value("approval_kind", std::string()) != "action" ||
      rule.value("tool", std::string()) != item.value("tool", std::string())) {
    return false;
  }
  const auto arguments = item.value("arguments", json::object());
  // items() refers to its object, so the object must outlive the loop.
  const auto rule_arguments = rule.value("arguments", json::object());
  for (const auto& [key, allowed] : rule_arguments.items()) {
    if (!allowed.is_array() || !arguments.contains(key)) {
      return false;
    }
    const auto text = ArgumentText(arguments.at(key));
    if (std::none_of(allowed.begin(), allowed.end(),
                     [&](const json& value) { return value.is_string() && value == text; })) {
      return false;
    }
  }
  return true;
}

bool CampusInboxService::PolicyHasRule(const json& office, const json& rule) {
  if (!office.is_object()) {
    return false;
  }
  const auto allow = office.value("policies", json::object())
                         .value("dangerous", json::object())
                         .value("allow", json::array());
  const auto tool = rule.value("tool", std::string());
  const auto arguments = rule.value("arguments", json::object());
  return std::any_of(allow.begin(), allow.end(), [&](const json& entry) {
    return entry.is_object() && entry.value("tool", std::string()) == tool &&
           entry.value("arguments", json::object()) == arguments;
  });
}

std::string CampusInboxService::RefusalReason(const json& inbox, const Item& item,
                                              const json& rule) const {
  const auto* found = FindApproval(inbox, item);
  if (found == nullptr) {
    return "unknown_item";
  }
  if (found->value("approval_kind", std::string()) == "action" &&
      found->value("risk", std::string()) == "normal") {
    return "";
  }
  if (rule.is_null()) {
    return "high_risk";
  }
  if (!RuleMatches(rule, *found)) {
    return "rule_does_not_match";
  }
  if (!PolicyHasRule(offices_.DesiredOffice(item.plane), rule)) {
    return "rule_not_in_policy";
  }
  return "";
}

json CampusInboxService::Send(const std::vector<Item>& items, const std::string& suffix_prefix,
                              const std::string& suffix_end, const json& payload) const {
  json results = json::array();
  int done = 0;
  for (const auto& item : items) {
    const auto response = offices_.Post(item.plane, suffix_prefix + item.id + suffix_end, payload);
    const bool ok = response.status_code >= 200 && response.status_code < 300;
    done += ok ? 1 : 0;
    json result{{"plane", item.plane}, {"id", item.id}, {"ok", ok},
                {"status", response.status_code}};
    if (!ok) {
      const auto code = PlaneOfficeService::ErrorCode(response);
      result["error"] = code.empty() ? "office_error" : code;
    }
    results.push_back(std::move(result));
  }
  return json{{"results", results},
              {"done", done},
              {"failed", static_cast<int>(items.size()) - done}};
}

json CampusInboxService::Decide(const json& body, const json& inbox) const {
  const auto decision = body.value("decision", std::string());
  if (decision != "approve" && decision != "reject") {
    throw CampusRequestError(400, "invalid_decision", "decision must be approve or reject");
  }
  const auto items = ParseItems(body);
  const auto rule = body.value("rule", json());
  if (!rule.is_null() && (!rule.is_object() || !rule.contains("tool"))) {
    throw CampusRequestError(400, "invalid_rule", "rule must be an object with a tool");
  }
  // One approval at a time is the signature of the operator. A group of
  // approvals is signed only when each one has normal risk or a rule of the
  // plane policy covers it.
  if (decision == "approve" && items.size() > 1) {
    json refused = json::array();
    for (const auto& item : items) {
      const auto reason = RefusalReason(inbox, item, rule);
      if (!reason.empty()) {
        refused.push_back({{"plane", item.plane}, {"id", item.id}, {"reason", reason}});
      }
    }
    if (!refused.empty()) {
      throw CampusRequestError(
          409, "high_risk_needs_rule",
          "approve these items one at a time, or add a matching rule to the plane policy first",
          json{{"items", refused}});
    }
  }
  auto result = Send(items, "/approvals/", "", json{{"decision", decision}});
  result["decision"] = decision;
  return result;
}

json CampusInboxService::Answer(const json& body) const {
  const auto text = body.value("text", json());
  if (!text.is_string() ||
      text.get<std::string>().find_first_not_of(" \t\r\n") == std::string::npos ||
      text.get<std::string>().size() > kMaxTextChars) {
    throw CampusRequestError(400, "invalid_text",
                             "text must be a non-empty string of at most " +
                                 std::to_string(kMaxTextChars) + " characters");
  }
  return Send(ParseItems(body), "/goals/", "/answer", json{{"text", text}});
}

}  // namespace naim::controller
