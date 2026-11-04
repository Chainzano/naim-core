#pragma once
#include "naim/execution/process_sessions.h"

namespace naim::execution::detail {
// Private owner-journal codec. It does not restore an active VT parser or grant
// input.
std::string encode_terminal_snapshot(const TerminalFrame &frame,
                                     std::uint64_t offset);
OwnedTerminalSnapshot
decode_terminal_snapshot(const std::string &encoded,
                         const ProcessSessionLimits &limits);
} // namespace naim::execution::detail
