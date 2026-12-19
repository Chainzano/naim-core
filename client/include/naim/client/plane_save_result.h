#pragma once

#include "naim/client/client_response.h"

namespace naim::client {

struct PlaneSaveResult {
  // false: the plane changed after the state was read, and nothing is saved.
  bool saved = false;
  // The change applies after a restart of the plane.
  bool restart_required = false;
  // The answer of planes.update. Empty if nothing is saved.
  ClientResponse answer = {};
};

}  // namespace naim::client
