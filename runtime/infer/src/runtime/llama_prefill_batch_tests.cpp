#include "naim/runtime/infer/runtime/llama_prefill_batch.h"

#include <cstdlib>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using naim::infer::LlamaPrefillBatch;
using naim::infer::LlamaPrefillBatchPolicy;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("llama prefill batch: " + message);
  }
}

// Sets an environment variable for the scope and restores the old value.
class ScopedEnvironmentVariable final {
 public:
  ScopedEnvironmentVariable(const char* name, const std::string& value) : name_(name) {
    if (const char* old_value = std::getenv(name_)) {
      old_value_ = old_value;
    }
    Expect(setenv(name_, value.c_str(), 1) == 0, std::string("set ") + name_);
  }

  ~ScopedEnvironmentVariable() {
    if (old_value_) {
      setenv(name_, old_value_->c_str(), 1);
    } else {
      unsetenv(name_);
    }
  }

  ScopedEnvironmentVariable(const ScopedEnvironmentVariable&) = delete;
  ScopedEnvironmentVariable& operator=(const ScopedEnvironmentVariable&) = delete;

 private:
  const char* name_;
  std::optional<std::string> old_value_;
};

// Unsets an environment variable for the scope and restores the old value.
class UnsetEnvironmentVariable final {
 public:
  explicit UnsetEnvironmentVariable(const char* name) : name_(name) {
    if (const char* old_value = std::getenv(name_)) {
      old_value_ = old_value;
    }
    Expect(unsetenv(name_) == 0, std::string("unset ") + name_);
  }

  ~UnsetEnvironmentVariable() {
    if (old_value_) {
      setenv(name_, old_value_->c_str(), 1);
    }
  }

  UnsetEnvironmentVariable(const UnsetEnvironmentVariable&) = delete;
  UnsetEnvironmentVariable& operator=(const UnsetEnvironmentVariable&) = delete;

 private:
  const char* name_;
  std::optional<std::string> old_value_;
};

void CheckDefaultTiers() {
  const UnsetEnvironmentVariable batch("NAIM_LLAMA_BATCH_SIZE");
  const UnsetEnvironmentVariable ubatch("NAIM_LLAMA_UBATCH_SIZE");
  const auto tiers = LlamaPrefillBatchPolicy::ResolveTiers();
  Expect(tiers == std::vector<LlamaPrefillBatch>({{4096, 4096}, {4096, 2048}, {2048, 1024}, {2048, 512}}),
         "default tiers: 4096/4096, 4096/2048, 2048/1024, then the llama.cpp defaults 2048/512");
  Expect(LlamaPrefillBatchPolicy::DefaultBatch() == LlamaPrefillBatch{2048, 1024},
         "library engine default: logical default with doubled ubatch");
  std::cout << "ok: default prefill tiers\n";
}

void CheckExplicitOverrides() {
  {
    const ScopedEnvironmentVariable batch("NAIM_LLAMA_BATCH_SIZE", "8192");
    const ScopedEnvironmentVariable ubatch("NAIM_LLAMA_UBATCH_SIZE", "1024");
    Expect(LlamaPrefillBatchPolicy::ResolveTiers() == std::vector<LlamaPrefillBatch>({{8192, 1024}}),
           "both overrides pin a single tier");
  }
  {
    const ScopedEnvironmentVariable batch("NAIM_LLAMA_BATCH_SIZE", "4096");
    const UnsetEnvironmentVariable ubatch("NAIM_LLAMA_UBATCH_SIZE");
    Expect(LlamaPrefillBatchPolicy::ResolveTiers() == std::vector<LlamaPrefillBatch>({{4096, 2048}}),
           "batch only: ubatch follows up to 2048");
  }
  {
    const UnsetEnvironmentVariable batch("NAIM_LLAMA_BATCH_SIZE");
    const ScopedEnvironmentVariable ubatch("NAIM_LLAMA_UBATCH_SIZE", "4096");
    Expect(LlamaPrefillBatchPolicy::ResolveTiers() == std::vector<LlamaPrefillBatch>({{2048, 2048}}),
           "ubatch above the batch is clamped to the batch");
  }
  {
    const ScopedEnvironmentVariable batch("NAIM_LLAMA_BATCH_SIZE", "512");
    const UnsetEnvironmentVariable ubatch("NAIM_LLAMA_UBATCH_SIZE");
    Expect(LlamaPrefillBatchPolicy::ResolveTiers() == std::vector<LlamaPrefillBatch>({{512, 512}}),
           "small batch only: ubatch clamps to the batch");
  }
  {
    const ScopedEnvironmentVariable batch("NAIM_LLAMA_BATCH_SIZE", "0");
    const ScopedEnvironmentVariable ubatch("NAIM_LLAMA_UBATCH_SIZE", "abc");
    Expect(LlamaPrefillBatchPolicy::ResolveTiers().size() == 4,
           "non-positive and non-numeric overrides fall back to the tiers");
  }
  std::cout << "ok: explicit prefill overrides\n";
}

void CheckApplyToArgs() {
  std::vector<std::string> args = {"/runtime/bin/llama-server", "--host", "127.0.0.1",
                                    "--model", "/m.gguf"};
  LlamaPrefillBatchPolicy::ApplyToArgs(&args, LlamaPrefillBatch{4096, 2048});
  Expect(args == std::vector<std::string>({"/runtime/bin/llama-server", "--host", "127.0.0.1",
                                           "--model", "/m.gguf", "--batch-size", "4096",
                                           "--ubatch-size", "2048"}),
         "batch flags are appended when absent");

  // Every previous spelling is removed, in place, and exactly one pair stays.
  std::vector<std::string> stale = {"llama-server", "--batch-size", "512", "-b", "512",
                                    "--batch-size=512", "-b512", "--ubatch-size", "256",
                                    "-ub", "256", "--ubatch-size=256", "-ub256", "--jinja"};
  LlamaPrefillBatchPolicy::ApplyToArgs(&stale, LlamaPrefillBatch{2048, 1024});
  Expect(stale == std::vector<std::string>({"llama-server", "--jinja", "--batch-size", "2048",
                                           "--ubatch-size", "1024"}),
         "stale batch flags in all forms are replaced");

  LlamaPrefillBatchPolicy::ApplyToArgs(&stale, LlamaPrefillBatch{2048, 512});
  Expect(stale == std::vector<std::string>({"llama-server", "--jinja", "--batch-size", "2048",
                                           "--ubatch-size", "512"}),
         "applying twice keeps exactly one pair");
  LlamaPrefillBatchPolicy::ApplyToArgs(nullptr, LlamaPrefillBatch{2048, 512});
  std::cout << "ok: prefill batch arguments\n";
}

}  // namespace

int llama_prefill_batch_tests() {
  CheckDefaultTiers();
  CheckExplicitOverrides();
  CheckApplyToArgs();
  return 0;
}
