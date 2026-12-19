#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/plane/controller_state_service.h"
#include "naim/control/plane/plane_desired_state_request_parser.h"

namespace naim::controller {

// Makes the new desired state of a plane from the body of a request. It saves
// nothing. A wrong request is a std::invalid_argument or a JSON exception.
class PlaneStateChanges final {
 public:
  using Upsert = PlaneDesiredStateRequestParser::ParsedUpsertRequest;

  // PlaneApprovalGuard applies to an MCP key, not to a person.
  enum class Author { kPerson, kMcpKey };

  struct Proposal {
    std::optional<std::string> plane_name;
    // Nothing for a patch of a plane that does not exist.
    std::optional<Upsert> upsert;
  };

  explicit PlaneStateChanges(std::string db_path);

  Upsert Create(const nlohmann::json& body, Author author) const;

  // The upsert body for the current state with a JSON merge patch (RFC 7386),
  // body.patch. Fields that a client cannot read back, such as credentials in
  // app environment values, stay as they are. Hold a PlaneStateLock from this
  // call to the save. Nothing when the plane does not exist.
  std::optional<nlohmann::json> Patch(const ControllerStateService& state,
                                      const std::string& plane_name,
                                      const std::string& body, Author author) const;

  // The state that a client wants to check before it saves it: body.patch,
  // body.desired_state_v2 or body.desired_state.
  Proposal Propose(const nlohmann::json& body) const;

 private:
  std::string db_path_;
  PlaneDesiredStateRequestParser parser_;
};

}  // namespace naim::controller
