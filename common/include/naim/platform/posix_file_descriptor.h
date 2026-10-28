#pragma once

#if !defined(_WIN32)
namespace naim::platform {

// Sole owner of an admitted POSIX descriptor. Copying cannot duplicate ownership.
class PosixFileDescriptor {
 public:
  explicit PosixFileDescriptor(int descriptor) noexcept;
  ~PosixFileDescriptor();
  PosixFileDescriptor(const PosixFileDescriptor&) = delete;
  PosixFileDescriptor& operator=(const PosixFileDescriptor&) = delete;

  int Get() const noexcept;
  void Swap(PosixFileDescriptor& other) noexcept;

 private:
  int descriptor_;
};

}  // namespace naim::platform
#endif
