#include "server-naim-interactive-lending.h"

#include <iostream>
#include <stdexcept>

namespace {

using Action = server_naim_lending_action;

void Expect(Action actual, Action expected, const char* message) {
  if (actual != expected) throw std::runtime_error(message);
}

void InteractivePauseEndsOnTime() {
  server_naim_lending_window window;
  Expect(window.advance(10, true, false, false), Action::pause,
         "interactive work pauses borrowed decode");
  Expect(window.advance(400009, true, false, false), Action::pause,
         "the pause continues inside the time limit");
  Expect(window.advance(400010, true, false, false), Action::fairness,
         "a borrowed decoder gets a cycle after the time limit");
  if (!window.record_borrowed_progress()) {
    throw std::runtime_error("a decoded borrowed row completes the fairness cycle");
  }
  Expect(window.advance(400011, true, false, false), Action::pause,
         "priority returns after the borrowed decoder gets a cycle");
  Expect(window.advance(400012, false, false, false), Action::run,
         "borrowed decode resumes when interactive work leaves");
}

void InteractivePauseEndsAfterBoundedRounds() {
  server_naim_lending_window window;
  for (int round = 0; round < 32; ++round) {
    Expect(window.advance(round, true, true, true), Action::pause,
           "interactive work takes priority over borrowed prefill");
  }
  Expect(window.advance(32, true, true, true), Action::fairness,
         "borrowed prefill gets a cycle after the round limit");
  for (int round = 33; round < 40; ++round) {
    Expect(window.advance(round, true, true, true), Action::fairness,
           "intervening interactive work cannot reset the loan's progress requirement");
  }
  if (!window.record_borrowed_progress() || window.record_borrowed_progress()) {
    throw std::runtime_error("decoded borrowed prefill ends the fairness interval once");
  }
  Expect(window.advance(40, true, true, true), Action::pause,
         "interactive priority resumes once borrowed prefill makes progress");
}

void WallClockBudgetCannotPause() {
  if (server_naim_can_pause_borrowed(100) || !server_naim_can_pause_borrowed(0) ||
      !server_naim_can_pause_borrowed(-1)) {
    throw std::runtime_error("positive wall-clock generation limits keep native scheduling");
  }
}

void PrefillDeferralIsBounded() {
  server_naim_lending_window window;
  Expect(window.advance(10, false, true, false), Action::run,
         "prefill starts when there is no measured pressure");
  Expect(window.advance(11, false, true, true), Action::defer_prefill,
         "prefill waits when an ordinary decoder can finish first");
  Expect(window.advance(64011, false, true, true), Action::run,
         "prefill starts when the short deferral expires");
  Expect(window.advance(64012, false, true, true), Action::run,
         "one prompt cannot defer again after its time limit");
  Expect(window.advance(64013, false, false, true), Action::run,
         "decode and partial prefill are outside initial prefill deferral");
  for (int round = 0; round < 8; ++round) {
    Expect(window.advance(64014 + round, false, true, true), Action::defer_prefill,
           "a later prompt gets its own deferral budget");
  }
  Expect(window.advance(64022, false, true, true), Action::run,
         "prefill starts after eight deferral rounds");
}

void EarlyDecodeGuardIsBounded() {
  using Guard = server_naim_decode_guard;
  if (!Guard::early_decode(101, 100, 0) || !Guard::early_decode(40099, 100, 3) ||
      Guard::early_decode(40100, 100, 3) || Guard::early_decode(101, 100, 4) ||
      Guard::early_decode(101, 0, 0)) {
    throw std::runtime_error("priority applies to the first four decode steps within 40 ms of the first token");
  }

  Guard rounds;
  if (rounds.defer(120, [] { return 127u; })) {
    throw std::runtime_error("a prompt with fewer than 128 uncached rows can start normally");
  }
  unsigned estimates = 0;
  const auto long_prompt = [&] {
    ++estimates;
    return 128u;
  };
  for (int step = 0; step < 4; ++step) {
    if (!rounds.defer(1000 + step, long_prompt)) {
      throw std::runtime_error("a long prompt can wait for up to four decode rounds");
    }
  }
  if (rounds.defer(1004, long_prompt) || rounds.defer(41000, long_prompt)) {
    throw std::runtime_error("overlapping decoders cannot renew one prompt's delay");
  }
  if (estimates != 1) {
    throw std::runtime_error("a deferred prompt checks its reusable prefix once");
  }

  Guard deadline;
  if (!deadline.defer(10, long_prompt) || !deadline.defer(40009, long_prompt) ||
      deadline.defer(40010, long_prompt)) {
    throw std::runtime_error("a prompt must start once its 40 ms delay expires");
  }
}

void SinglePrefillAdmissionRequiresActualRows() {
  using Batch = server_naim_single_prefill_batch;
  Batch batch;
  if (!batch.can_add_prompt() || batch.record_rows(0) || !batch.can_add_prompt()) {
    throw std::runtime_error("a prompt that adds no rows leaves the batch available");
  }
  if (!batch.record_rows(64) || batch.can_add_prompt() || batch.record_rows(1)) {
    throw std::runtime_error("the first prompt with rows claims the batch");
  }
  if (!Batch{}.can_add_prompt()) {
    throw std::runtime_error("the next batch can accept a prompt");
  }
}

void SinglePrefillPreservesProgressAndFairness() {
  using Batch = server_naim_single_prefill_batch;
  using Stage = Batch::stage;
  const auto oldest = Batch::order(Stage::waiting, false, 1, 3);
  const auto running = Batch::order(Stage::running, false, 2, 0);
  const auto loan_due = Batch::order(Stage::waiting, true, 3, 1);
  const auto young = Batch::order(Stage::waiting, false, 4, 2);
  const auto inactive = Batch::order(Stage::idle, false, 0, 0);
  if (!(loan_due < running && running < oldest && oldest < young && young < inactive)) {
    throw std::runtime_error("fairness, partial prefill, and older waiting prompts retain priority");
  }
  if (Batch::can_reorder(1) || !Batch::can_reorder(0) || !Batch::can_reorder(-1)) {
    throw std::runtime_error("a positive wall-clock limit keeps the native prefill order");
  }
}

void AdaptivePrefillHonorsExplicitOverrides() {
  using Mode = server_naim_prefill_mode;
  if (server_naim_read_prefill_mode(nullptr) != Mode::adaptive ||
      server_naim_read_prefill_mode("adaptive") != Mode::adaptive ||
      server_naim_read_prefill_mode("0") != Mode::off ||
      server_naim_read_prefill_mode("1") != Mode::always) {
    throw std::runtime_error("adaptive is the default and explicit off and always still work");
  }
}

void AdaptivePrefillUsesUncachedPressureAndKeepsLongTailsSeparate() {
  constexpr int microbatch = 512;
  server_naim_prefill_pressure short_only;
  short_only.observe(157, microbatch, false);
  short_only.observe(430, microbatch, false);
  if (short_only.split()) {
    throw std::runtime_error("short prompts retain continuous batching");
  }

  server_naim_prefill_pressure mixed;
  mixed.observe(1682, microbatch, false);
  mixed.observe(157, microbatch, false);
  if (mixed.split()) {
    throw std::runtime_error("one new long prompt does not require serialization");
  }
  mixed.observe(512, microbatch, false);
  if (!mixed.split()) {
    throw std::runtime_error("two prompts of at least one microbatch require serialization");
  }

  server_naim_prefill_pressure tail;
  tail.observe(4, microbatch, true);
  tail.observe(0, microbatch, false);
  if (tail.split()) {
    throw std::runtime_error("a long tail can proceed alone");
  }
  tail.observe(157, microbatch, false);
  if (!tail.split()) {
    throw std::runtime_error("an admitted long prompt keeps its final rows separate");
  }
}

void AdaptivePrefillEstimatesOnceAndBoundsShortPriority() {
  server_naim_prefill_task waiting;
  unsigned estimates = 0;
  const auto estimate = [&] {
    ++estimates;
    return 32;
  };
  if (waiting.remaining_at_start(estimate) != 32 || waiting.remaining_at_start(estimate) != 32 || estimates != 1) {
    throw std::runtime_error("a waiting prompt estimates its reusable prefix once");
  }
  if (waiting.short_bypassed || !waiting.record_short_bypass() || waiting.record_short_bypass()) {
    throw std::runtime_error("one waiting long prompt can be passed once");
  }
  waiting = {};
  if (waiting.short_bypassed || waiting.rows != 0 || !waiting.record_short_bypass()) {
    throw std::runtime_error("a new request gets a separate estimate and bypass limit");
  }

  using Batch = server_naim_single_prefill_batch;
  using Stage = Batch::stage;
  const auto loan_due = Batch::order(Stage::waiting, true, 4, 3);
  const auto running = Batch::order(Stage::running, false, 2, 0);
  const auto short_first = Batch::order(Stage::waiting, false, 3, 1, true);
  const auto oldest_waiting = Batch::order(Stage::waiting, false, 1, 2);
  if (!(loan_due < running && running < short_first && short_first < oldest_waiting)) {
    throw std::runtime_error("short interactive priority follows borrowed fairness and prefill already in progress");
  }
}

void ShortPrefillRequiresMixedRowsAboveThePhysicalBatch() {
  constexpr int microbatch = 512;
  if (server_naim_short_prefill_overlaps(50, 462, microbatch) ||
      !server_naim_short_prefill_overlaps(50, 463, microbatch) ||
      server_naim_short_prefill_overlaps(50, 64, microbatch) ||
      server_naim_short_prefill_overlaps(257, 800, microbatch) ||
      server_naim_short_prefill_overlaps(0, 800, microbatch)) {
    throw std::runtime_error("short prefill protection applies only when its rows and another prompt exceed a microbatch");
  }
}

void ShortPrefillRepaysTheDisplacedPromptOnce() {
  server_naim_prefill_task displaced;
  if (!displaced.protect_short() || !displaced.owes_short_turn ||
      displaced.repay_short(0) || !displaced.owes_short_turn ||
      displaced.protect_short() || !displaced.owes_short_turn ||
      !displaced.repay_short(1) || displaced.owes_short_turn ||
      displaced.repay_short(1) || displaced.protect_short()) {
    throw std::runtime_error("one bypass is repaid on actual prefill rows and cannot renew for the same task");
  }

  using Batch = server_naim_single_prefill_batch;
  using Stage = Batch::stage;
  const auto ordinary_running = Batch::order(Stage::running, false, 1, 0);
  const auto short_or_repayment = Batch::order(Stage::waiting, false, 2, 1, false, true);
  const auto loan_due = Batch::order(Stage::waiting, true, 3, 2);
  if (!(loan_due < short_or_repayment && short_or_repayment < ordinary_running)) {
    throw std::runtime_error("borrowed fairness precedes the one protected short turn or its repayment");
  }
  if (!server_naim_prefill_precedes(true, 2, true, 3) ||
      !server_naim_prefill_precedes(true, 2, false, 1) ||
      server_naim_prefill_precedes(false, 1, true, 2)) {
    throw std::runtime_error("the next regular prompt is the oldest in-progress prompt before any waiting work");
  }
}

void LongPrefillAlignmentKeepsTheOriginalLogicalCapacity() {
  constexpr int batch = 2048;
  constexpr int microbatch = 512;
  if (!server_naim_align_long_prefill(1682, 1682, 4, batch, microbatch) ||
      !server_naim_align_long_prefill(512, 512, 0, batch, microbatch) ||
      server_naim_align_long_prefill(1682, 1682, 367, batch, microbatch) ||
      server_naim_align_long_prefill(2049, 100, 4, batch, microbatch) ||
      server_naim_align_long_prefill(511, 511, 4, batch, microbatch)) {
    throw std::runtime_error("only long evaluated prompts that fit the original logical batch start aligned");
  }
}

void AlignedLongSpansPreserveAbsoluteOutputRows() {
  server_naim_prefill_spans spans;
  spans.add(3, 1685);
  spans.add(1685, 1689);
  if (spans.rows_to_boundary(0, 1700) != 3 ||
      spans.rows_to_boundary(3, 1697) != 1682 ||
      spans.rows_to_boundary(1685, 15) != 4 ||
      spans.rows_to_boundary(1689, 11) != 11 ||
      !spans.starts_split_span(3, 1700) || !spans.starts_split_span(1685, 1700)) {
    throw std::runtime_error("decode, each long prompt span, and following rows keep separate native submissions");
  }
  if (spans.rows_to_boundary(3, 256) != 256 ||
      spans.rows_to_boundary(259, 2048) != 1426 ||
      spans.starts_split_span(259, 1700)) {
    throw std::runtime_error("a smaller native retry stays inside the same absolute prompt span");
  }
  spans.clear();
  spans.add(0, 1682);
  if (spans.rows_to_boundary(0, 1682) != 1682 || spans.starts_split_span(0, 1682)) {
    throw std::runtime_error("a prompt without peers keeps one native submission");
  }
}

void FoldOnlyTailBoundariesThatKeepNativeMicrobatchesSeparate() {
  struct Row {
    int id_slot;
    bool is_prompt;
  };
  std::vector<Row> rows{{2, false}, {3, false}, {0, true}, {0, true}, {1, true}};
  const auto row_at = [&](int row) -> const Row& { return rows.at(row); };
  server_naim_prefill_spans spans;
  spans.add(2, 4);
  spans.try_fold_decode_prefix(128, row_at);
  if (spans.folded_prompt_row(0) != 2 || spans.rows_to_boundary(0, 5) != 4 ||
      spans.rows_to_boundary(4, 1) != 1 || spans.folded_prompt_row(4) != -1) {
    throw std::runtime_error("a disjoint decode group can share the native submission through the tail boundary");
  }
  spans.unfold_decode_prefix();
  if (spans.rows_to_boundary(0, 5) != 2 || spans.rows_to_boundary(2, 3) != 2) {
    throw std::runtime_error("a failed fold restores both original boundaries for retry");
  }

  // The predecessor can join the protected prompt in a sequential microbatch.
  rows[2].id_slot = rows[3].id_slot = 3;
  spans.try_fold_decode_prefix(128, row_at);
  if (spans.folded_prompt_row(0) != -1) {
    throw std::runtime_error("an adjacent decoder leaves the protected submission separate");
  }
  rows[2].id_slot = rows[3].id_slot = 0;
  rows[0].is_prompt = true;
  spans.try_fold_decode_prefix(128, row_at);
  if (spans.folded_prompt_row(0) != -1) {
    throw std::runtime_error("only a decode prefix can fold");
  }
  rows[0].is_prompt = false;
  spans.try_fold_decode_prefix(1, row_at);
  if (spans.folded_prompt_row(0) != -1) {
    throw std::runtime_error("a prompt span above the tail limit keeps its own submission");
  }
}

void QueueBudgetUsesObservedDecoderCadenceAndPrefillCost() {
  using Budget = server_naim_queue_budget;
  using Action = Budget::action;
  Budget budget;
  if (Budget::decode_slack(101000, 100000, 0, true) != 23000 ||
      Budget::decode_slack(170000, 100000, 50000, true) != 5000 ||
      Budget::decode_slack(101000, 100000, 0, false) != 44000) {
    throw std::runtime_error("decoder slack uses the last output and the observed interval, including the first step");
  }
  if (budget.choose(512, 100000, 0, 0, false, false).next != Action::native) {
    throw std::runtime_error("a prefill that fits the remaining decode budget can proceed");
  }
  budget.observe_prefill(512, 153600);
  const auto pressured = budget.choose(512, 100000, 0, 0, false, false);
  if (pressured.next != Action::decode_turn || !pressured.pressure) {
    throw std::runtime_error("measured prefill cost can make the same decoder slack insufficient");
  }
}

void QueueBudgetTurnsOverAtTheExactWaitLimit() {
  using Budget = server_naim_queue_budget;
  using Action = Budget::action;
  const Budget budget;
  // 512 * 180 us service; the prefill limit is twice the service plus 40 ms.
  constexpr int64_t limit = 224320;
  const auto before = budget.choose(512, 0, 319, 224, false, false);
  const auto enough = budget.choose(512, 0, 320, 224, false, false);
  const auto engine_only = budget.choose(512, 0, limit, 0, false, false);
  const auto already_yielded = budget.choose(512, 0, 320, 224, true, false);
  if (before.next != Action::decode_turn ||
      enough.next != Action::aged_prefill || !enough.worker_aged ||
      engine_only.next != Action::aged_prefill || engine_only.worker_aged ||
      already_yielded.next != Action::aged_prefill || already_yielded.worker_aged) {
    throw std::runtime_error("worker and engine time turn the budget at the exact limit with counterfactual attribution");
  }
  if (budget.choose(512, 100000, 0, 0, true, true).next != Action::repay_prefill ||
      budget.choose(512, 0, 1, 0, true, false).next != Action::native) {
    throw std::runtime_error("one decode turn is followed by prefill progress and cannot repeat for the same task");
  }
}

}  // namespace

int main() {
  try {
    InteractivePauseEndsOnTime();
    InteractivePauseEndsAfterBoundedRounds();
    WallClockBudgetCannotPause();
    PrefillDeferralIsBounded();
    EarlyDecodeGuardIsBounded();
    SinglePrefillAdmissionRequiresActualRows();
    SinglePrefillPreservesProgressAndFairness();
    AdaptivePrefillHonorsExplicitOverrides();
    AdaptivePrefillUsesUncachedPressureAndKeepsLongTailsSeparate();
    AdaptivePrefillEstimatesOnceAndBoundsShortPriority();
    ShortPrefillRequiresMixedRowsAboveThePhysicalBatch();
    ShortPrefillRepaysTheDisplacedPromptOnce();
    LongPrefillAlignmentKeepsTheOriginalLogicalCapacity();
    AlignedLongSpansPreserveAbsoluteOutputRows();
    FoldOnlyTailBoundariesThatKeepNativeMicrobatchesSeparate();
    QueueBudgetUsesObservedDecoderCadenceAndPrefillCost();
    QueueBudgetTurnsOverAtTheExactWaitLimit();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
