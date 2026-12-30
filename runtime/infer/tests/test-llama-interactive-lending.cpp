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
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
