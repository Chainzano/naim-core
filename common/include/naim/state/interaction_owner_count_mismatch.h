#pragma once

#include <stdexcept>
#include <string>

namespace naim {

// The owner has a different number of sessions than the caller expects.
// Nothing was deleted.
class InteractionOwnerCountMismatch final : public std::runtime_error {
 public:
  InteractionOwnerCountMismatch(int expected, int found);
};

}  // namespace naim
