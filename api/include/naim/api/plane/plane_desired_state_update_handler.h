#pragma once

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/plane/plane_generation_conflict_reply.h"
#include "naim/control/plane/plane_desired_state_request_parser.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/plane_request_refused.h"

namespace naim::controller {

// Only the operator's single-plane PUT route uses this boundary. Keep request
// validation separate from rendering, persistence and runtime synchronization.
template <typename Apply, typename BuildResponse>
HttpResponse HandlePlaneDesiredStateUpdate(
    const HttpRequest& request,
    Apply apply,
    BuildResponse response) {
  const auto error_response = [&](int status, const std::exception& error) {
    return response(status, {{"status", status == 400 ? "bad_request" : "internal_error"},
                             {"message", error.what()}, {"path", request.path}});
  };

  nlohmann::json body;
  PlaneDesiredStateRequestParser::ParsedUpsertRequest parsed;
  try {
    body = request.body.empty() ? nlohmann::json::object()
                                : nlohmann::json::parse(request.body);
    // A wrong configuration is a runtime_error here. Translate it before any
    // apply callback can perform a mutation.
    parsed = PlaneDesiredStateRequestParser{}.ParseCheckedUpsertRequestBody(body);
  } catch (const nlohmann::json::exception& error) {
    return error_response(400, error);
  } catch (const std::invalid_argument& error) {
    return error_response(400, error);
  } catch (const std::runtime_error& error) {
    return error_response(400, error);
  } catch (const std::exception& error) {
    return error_response(500, error);
  }

  try {
    return response(200, apply(body, parsed));
  } catch (const naim::PlaneGenerationConflict& conflict) {
    return response(PlaneGenerationConflictReply::kStatus,
                    PlaneGenerationConflictReply::Payload(conflict));
  } catch (const naim::PlaneRequestRefused& error) {
    return error_response(400, error);
  } catch (const std::exception& error) {
    // Even JSON and other invalid_argument exceptions in this phase are server errors.
    return error_response(500, error);
  }
}

}  // namespace naim::controller
