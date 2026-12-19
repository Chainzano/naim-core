#pragma once

#include <filesystem>
#include <string>

#include "naim/install/app/hostd_registration_options.h"

namespace naim::launcher {

class HostdRegistrationService {
 public:
  void Connect(const HostdRegistrationOptions& options) const;

 private:
  std::string ReadPublicKeyBase64Argument(const std::string& value) const;
  std::string ReadTextFile(const std::filesystem::path& path) const;
  std::string Trim(const std::string& value) const;
};

}  // namespace naim::launcher
