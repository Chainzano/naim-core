#include "naim/host/peer/batch_encoding.h"

#include <stdexcept>
#include <zstd.h>

namespace naim::hostd {
namespace {
constexpr std::size_t kMaxChunk = 4 * 1024 * 1024;
}

std::optional<std::string> CompressBatchChunk(std::string_view input) {
  if (input.size() < 4096 || input.size() > kMaxChunk)
    return std::nullopt;
  // Do not pay for a full compression pass on high-entropy model data.
  if (input.size() > 65536) {
    char sample[65536];
    const auto n = ZSTD_compress(sample, sizeof(sample), input.data(),
                                 sizeof(sample), 1);
    if (ZSTD_isError(n) || n > sizeof(sample) * 95 / 100)
      return std::nullopt;
  }
  std::string result(input.size() * 95 / 100, '\0');
  const auto n = ZSTD_compress(result.data(), result.size(), input.data(),
                               input.size(), 1);
  if (ZSTD_isError(n))
    return std::nullopt;
  result.resize(n);
  return result;
}

std::string ExpandBatchChunk(std::string_view frame) {
  const auto size = ZSTD_getFrameContentSize(frame.data(), frame.size());
  if (!size || size > kMaxChunk || frame.size() >= size ||
      ZSTD_findFrameCompressedSize(frame.data(), frame.size()) != frame.size())
    throw std::runtime_error("Invalid compressed batch chunk.");
  std::string result(static_cast<std::size_t>(size), '\0');
  if (ZSTD_decompress(result.data(), result.size(), frame.data(), frame.size()) != size)
    throw std::runtime_error("Batch chunk decompression failed.");
  return result;
}
} // namespace naim::hostd
