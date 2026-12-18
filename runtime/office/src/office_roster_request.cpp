#include "naim/runtime/office/office_roster_request.h"

#include <stdexcept>
#include <utility>

namespace naim::office {

namespace {

using nlohmann::json;

}  // namespace

OfficeRosterRequest::OfficeRosterRequest(const json& body) {
  if (!body.is_object()) {
    throw std::invalid_argument("the body must be a JSON object");
  }
  if (const auto text = body.find("text"); text != body.end() && !text->is_null()) {
    if (!text->is_string()) {
      throw std::invalid_argument("text must be a text");
    }
    auto trimmed = Trim(text->get<std::string>());
    if (trimmed.empty() || trimmed.size() > kMaxTextBytes) {
      throw std::invalid_argument("text must have 1 to " + std::to_string(kMaxTextBytes) +
                                  " bytes");
    }
    text_ = std::move(trimmed);
  }
  if (const auto role = body.find("role"); role != body.end() && !role->is_null()) {
    if (!role->is_string() || role->get_ref<const std::string&>().size() > kMaxRoleBytes) {
      throw std::invalid_argument("role must be a text of at most " +
                                  std::to_string(kMaxRoleBytes) + " bytes");
    }
    role_ = role->get<std::string>();
  }
  if (const auto overrides = body.find("overrides"); overrides != body.end()) {
    if (!overrides->is_null() && !overrides->is_object()) {
      throw std::invalid_argument("overrides must be an object or null");
    }
    if (overrides->dump().size() > kMaxOverridesBytes) {
      throw std::invalid_argument("overrides is longer than " +
                                  std::to_string(kMaxOverridesBytes) + " bytes");
    }
    has_overrides_ = true;
    overrides_ = *overrides;
  }
}

OfficeRosterRequest OfficeRosterRequest::ForNewAgent(const json& body) {
  OfficeRosterRequest request(body);
  if (!request.text_) {
    throw std::invalid_argument("text is required for a new agent");
  }
  return request;
}

OfficeRosterRequest OfficeRosterRequest::ForChange(const json& body) {
  OfficeRosterRequest request(body);
  if (!request.role_.empty()) {
    throw std::invalid_argument("the role of an agent cannot change");
  }
  if (!request.text_ && !request.has_overrides_) {
    throw std::invalid_argument("text or overrides is required");
  }
  return request;
}

const std::optional<std::string>& OfficeRosterRequest::text() const { return text_; }

const std::string& OfficeRosterRequest::role() const { return role_; }

bool OfficeRosterRequest::has_overrides() const { return has_overrides_; }

const json& OfficeRosterRequest::overrides() const { return overrides_; }

std::string OfficeRosterRequest::Trim(const std::string& text) {
  constexpr const char* kSpace = " \t\r\n";
  const auto first = text.find_first_not_of(kSpace);
  if (first == std::string::npos) {
    return {};
  }
  const auto last = text.find_last_not_of(kSpace);
  return text.substr(first, last - first + 1);
}

}  // namespace naim::office
