#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace naim::hostd {
// Offsets always count original archive bytes, including after a retry.
std::optional<std::string> CompressBatchChunk(std::string_view input);
std::string ExpandBatchChunk(std::string_view frame);
} // namespace naim::hostd
