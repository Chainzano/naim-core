#pragma once

#if defined(_WIN32)
#include <memory>

#include "naim/core/platform_compat.h"

namespace naim::detail {

class WindowsPrivatePathSecurity final {
 public:
  explicit WindowsPrivatePathSecurity(bool directory);
  [[nodiscard]] SECURITY_ATTRIBUTES* attributes() { return &attributes_; }
  void Apply(HANDLE path) const;

 private:
  std::unique_ptr<void, decltype(&LocalFree)> descriptor_{nullptr, LocalFree};
  SECURITY_ATTRIBUTES attributes_{};
};

}  // namespace naim::detail
#endif
