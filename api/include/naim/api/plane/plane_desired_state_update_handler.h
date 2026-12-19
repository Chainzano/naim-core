#pragma once

#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/plane/plane_generation_conflict_reply.h"
#include "naim/control/plane/plane_desired_state_request_parser.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/desired_state_v2_validator.h"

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
    parsed = PlaneDesiredStateRequestParser{}.ParseUpsertRequestBody(body);
    if (parsed.source_label == "api/v2") {
      // This pure validator reports invalid configuration as runtime_error.
      // Translate it here, before any apply callback can perform a mutation.
      naim::DesiredStateV2Validator::ValidateOrThrow(parsed.desired_state_payload);
    }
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
  } catch (const std::exception& error) {
    // Even JSON and invalid_argument exceptions in this phase are server errors.
    return error_response(500, error);
  }
}
