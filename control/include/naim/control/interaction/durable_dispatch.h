#pragma once

#include <optional>
#include <stop_token>
#include <thread>

#include "naim/control/interaction/interaction_dispatch_queue.h"
#include "naim/control/settings/controller_node_names.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

std::shared_ptr<InteractionDispatchQueue::Permit> AcquireDurable(
    const std::shared_ptr<InteractionDispatchQueue>& queue,
    const std::string& db_path, const std::string& lane,
    InteractionRequestClass kind,
    std::chrono::steady_clock::time_point deadline,
    InteractionDispatchQueue::BackgroundPolicy policy =
        InteractionDispatchQueue::BackgroundPolicy::AllowAging,
    const std::string& request_id = {},
    const InteractionDispatchQueue::AdmissionCheck& admission = {},
    bool no_wait = false);

// Only an explicitly keyed image operation can continue without its HTTP
// caller.
std::optional<HttpResponse> RunDurableImage(const std::string& db_path,
                                            const ControllerNodeNames& nodes,
                                            const std::string& plane,
                                            int generation,
                                            const std::string& app,
                                            const std::string& body,
                                            const std::string& request_id = {});

std::jthread RecoverDispatch(const std::string& db_path,
                             ControllerNodeNames nodes,
                             std::stop_token shutdown);

}  // namespace naim::controller
