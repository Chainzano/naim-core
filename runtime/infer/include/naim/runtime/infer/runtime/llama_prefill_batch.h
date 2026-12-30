#pragma once

#include <string>
#include <vector>

namespace naim::infer {

// The prefill batch of one llama-server start: --batch-size (the logical
// batch, n_batch) and --ubatch-size (the physical GPU micro-batch, n_ubatch).
// The GPU work runs in ubatch chunks, so raising only --batch-size above the
// llama.cpp default of 2048 does not speed prefill up; both values go up
// together. The llama.cpp defaults are batch 2048 and ubatch 512.
struct LlamaPrefillBatch {
  int batch_size = 2048;
  int ubatch_size = 1024;

  bool operator==(const LlamaPrefillBatch&) const = default;
};

class LlamaPrefillBatchPolicy final {
 public:
  // The batch of the embedded llama library engine: the logical default of
  // llama.cpp with the ubatch doubled.
  static LlamaPrefillBatch DefaultBatch();

  // The tiers a llama-server start tries in order: 4096/4096, then 4096/2048,
  // then 2048/1024, then 2048/512 (the llama.cpp defaults). The caller downgrades to the next
  // tier after a GPU memory shortage of the preflight check, so the logical
  // batch never drops below its default and the start is never worse than
  // stock llama.cpp. NAIM_LLAMA_BATCH_SIZE / NAIM_LLAMA_UBATCH_SIZE pin a
  // single tier instead (the preflight still gates the start).
  static std::vector<LlamaPrefillBatch> ResolveTiers();

  // Removes any --batch-size/-b and --ubatch-size/-ub already present (in
  // separate, = or joined form) and appends the canonical flags, so a
  // profile llama_args entry cannot silently override the chosen tier.
  static void ApplyToArgs(std::vector<std::string>* args, LlamaPrefillBatch batch);
};

}  // namespace naim::infer
