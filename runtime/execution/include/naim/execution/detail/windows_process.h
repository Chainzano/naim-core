#pragma once
#if defined(_WIN32)
#include "naim/execution/detail/process_transport.h"
namespace naim::execution::detail {
// Only a trusted AppContainer admission adapter supplies this SID.
std::unique_ptr<ProcessTransport> make_windows_process_transport(
    const ProcessLaunch &launch, ProcessOutputObserver observer,
    const std::string &app_container_sid, std::shared_ptr<void> lifetime = {});
} // namespace naim::execution::detail
#endif
