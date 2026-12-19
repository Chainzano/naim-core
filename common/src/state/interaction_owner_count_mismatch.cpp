#include "naim/state/interaction_owner_count_mismatch.h"

namespace naim {

InteractionOwnerCountMismatch::InteractionOwnerCountMismatch(int expected, int found)
    : std::runtime_error("expected " + std::to_string(expected) + " sessions, found " +
                         std::to_string(found) + "; nothing was deleted") {}

}  // namespace naim
