#include "naim/runtime/infer/runtime/llama_prefill_batch.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <optional>

namespace naim::infer {

namespace {

std::optional<int> ParsePositiveIntEnv(const char* name) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') {
    return std::nullopt;
  }
  const std::string text(value);
  if (!std::all_of(text.begin(), text.end(), [](unsigned char ch) {
        return std::isdigit(ch) != 0;
      })) {
    return std::nullopt;
  }
  try {
    const long parsed = std::stol(text);
    if (parsed <= 0 || parsed > std::numeric_limits<int>::max()) {
      return std::nullopt;
    }
    return static_cast<int>(parsed);
  } catch (...) {
    return std::nullopt;
  }
}

bool IsJoinedShortFlag(const std::string& arg, const char* flag) {
  const std::string prefix(flag);
  if (arg.size() <= prefix.size() || arg.compare(0, prefix.size(), prefix) != 0) {
    return false;
  }
  return std::all_of(arg.begin() + static_cast<std::ptrdiff_t>(prefix.size()), arg.end(),
                     [](unsigned char ch) { return std::isdigit(ch) != 0; });
}

bool IsBatchFlag(const std::string& arg) {
  return arg == "--batch-size" || arg == "-b" || arg.starts_with("--batch-size=") ||
         IsJoinedShortFlag(arg, "-b");
}

bool IsUbatchFlag(const std::string& arg) {
  return arg == "--ubatch-size" || arg == "-ub" || arg.starts_with("--ubatch-size=") ||
         IsJoinedShortFlag(arg, "-ub");
}

}  // namespace

LlamaPrefillBatch LlamaPrefillBatchPolicy::DefaultBatch() {
  return LlamaPrefillBatch{2048, 1024};
}

std::vector<LlamaPrefillBatch> LlamaPrefillBatchPolicy::ResolveTiers() {
  const auto explicit_batch = ParsePositiveIntEnv("NAIM_LLAMA_BATCH_SIZE");
  const auto explicit_ubatch = ParsePositiveIntEnv("NAIM_LLAMA_UBATCH_SIZE");
  if (explicit_batch.has_value() || explicit_ubatch.has_value()) {
    const int batch_size = explicit_batch.value_or(DefaultBatch().batch_size);
    const int ubatch_size =
        std::min(explicit_ubatch.value_or(std::min(batch_size, 2048)), batch_size);
    return {LlamaPrefillBatch{batch_size, ubatch_size}};
  }
  return {LlamaPrefillBatch{4096, 4096}, LlamaPrefillBatch{4096, 2048},
          LlamaPrefillBatch{2048, 1024}, LlamaPrefillBatch{2048, 512}};
}

void LlamaPrefillBatchPolicy::ApplyToArgs(std::vector<std::string>* args,
                                          LlamaPrefillBatch batch) {
  if (args == nullptr) {
    return;
  }
  std::vector<std::string> result;
  result.reserve(args->size() + 4);
  for (std::size_t index = 0; index < args->size(); ++index) {
    const auto& arg = (*args)[index];
    if (IsBatchFlag(arg) || IsUbatchFlag(arg)) {
      // The separate form takes its value from the next argument, unless the
      // next argument is another flag.
      if ((arg == "--batch-size" || arg == "-b" || arg == "--ubatch-size" || arg == "-ub") &&
          index + 1 < args->size() && !(*args)[index + 1].starts_with("-")) {
        ++index;
      }
      continue;
    }
    result.push_back(arg);
  }
  result.insert(result.end(),
                {"--batch-size", std::to_string(batch.batch_size), "--ubatch-size",
                 std::to_string(batch.ubatch_size)});
  *args = std::move(result);
}

}  // namespace naim::infer
