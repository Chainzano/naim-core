#pragma once

#include <stdexcept>

namespace naim::launcher {

// The options of an installation or of a service command are wrong. Nothing is
// changed.
class InstallOptionsError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

}  // namespace naim::launcher
