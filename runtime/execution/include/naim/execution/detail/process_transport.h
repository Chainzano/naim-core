#pragma once
#include "naim/execution/process_session.h"

namespace naim::execution::detail {
// Native process mechanics only. Admission and confinement remain with Hands.
std::unique_ptr<ProcessTransport>
make_native_process_transport(const ProcessLaunch &launch,
                              ProcessOutputObserver observer);
} // namespace naim::execution::detail
