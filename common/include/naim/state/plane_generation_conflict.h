#pragma once

#include <stdexcept>
#include <string>

namespace naim {

// The plane changed after the caller read it. Nothing is saved.
class PlaneGenerationConflict final : public std::runtime_error {
 public:
  PlaneGenerationConflict(const std::string& plane_name, int expected, int current)
      : std::runtime_error("plane '" + plane_name + "' has generation " +
                           std::to_string(current) + ", not the expected generation " +
                           std::to_string(expected) +
                           ". Another change was saved. Read the plane again."),
        current_(current) {}

  int Current() const { return current_; }

 private:
  int current_;
};

}  // namespace naim
