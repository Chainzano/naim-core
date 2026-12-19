#pragma once

#include <nlohmann/json.hpp>
#include <string>

#include "naim/client/client.h"
#include "naim/client/plane_check.h"
#include "naim/client/plane_save_result.h"
#include "naim/client/plane_state.h"

namespace naim::client {

// Changes the desired state of a plane without the loss of a change of another
// user. The steps are Load, Patch, Check, Save and, if necessary, Restart. Each
// request throws ClientRefusedError or ClientTransportError.
class PlaneEditor final {
 public:
  // `client` must live longer than this object.
  explicit PlaneEditor(const Client& client) : client_(client) {}

  PlaneState Load(const std::string& plane) const;
  // The JSON merge patch that makes `changed` from the state: an empty object if
  // there is no change. Throws ClientRequestError if a patch cannot make this
  // change.
  static nlohmann::json Patch(const PlaneState& state, const nlohmann::json& changed);
  // Saves nothing.
  PlaneCheck Check(const PlaneState& state, const nlohmann::json& patch) const;
  // Call it only if the check permits the change. `state` is the plane from
  // before the change.
  PlaneSaveResult Save(const PlaneState& state, const nlohmann::json& patch) const;
  // Gives the answer of planes.restart.
  ClientResponse Restart(const std::string& plane) const;

 private:
  ClientResponse Call(const ClientRequest& request) const;

  const Client& client_;
};

}  // namespace naim::client
