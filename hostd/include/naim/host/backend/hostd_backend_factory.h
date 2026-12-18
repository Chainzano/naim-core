#pragma once

#include <memory>
#include <optional>
#include <string>

#include "naim/host/backend/hostd_backend.h"
#include "naim/host/backend/http_hostd_backend_support.h"

namespace naim::hostd {

class IHostdBackendFactory {
 public:
  virtual ~IHostdBackendFactory() = default;

  virtual std::unique_ptr<HostdBackend> CreateBackend(
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& controller_fingerprint,
      const std::optional<std::string>& onboarding_key,
      const std::optional<std::string>& onboarding_key_file,
      const std::string& node_name,
      const std::string& storage_root) const = 0;
};

class HostdBackendFactory final : public IHostdBackendFactory {
 public:
  explicit HostdBackendFactory(const IHttpHostdBackendSupport& support);

  std::unique_ptr<HostdBackend> CreateBackend(
      const std::optional<std::string>& db_path,
      const std::optional<std::string>& controller_url,
      const std::optional<std::string>& host_private_key_path,
      const std::optional<std::string>& controller_fingerprint,
      const std::optional<std::string>& onboarding_key,
      const std::optional<std::string>& onboarding_key_file,
      const std::string& node_name,
      const std::string& storage_root) const override;

 private:
  const IHttpHostdBackendSupport& support_;
};

}  // namespace naim::hostd
