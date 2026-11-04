#include "naim/platform/posix_file_descriptor.h"

#if !defined(_WIN32)
#include <utility>
#include <unistd.h>

namespace naim::platform {

PosixFileDescriptor::PosixFileDescriptor(int descriptor) noexcept : descriptor_(descriptor) {}

PosixFileDescriptor::~PosixFileDescriptor() {
  if (descriptor_ >= 0) ::close(descriptor_);
}

int PosixFileDescriptor::Get() const noexcept {
  return descriptor_;
}

void PosixFileDescriptor::Swap(PosixFileDescriptor& other) noexcept {
  std::swap(descriptor_, other.descriptor_);
}

}  // namespace naim::platform
#endif
