#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"

namespace naim::controller {

// The administrator operations of the controller links: list, identity,
// approval, check and revoke. Each operation authenticates the caller and
// needs an administrator. The signed exchange between controllers is in
// Naim::Api.
class TrainingControllerLinkService final {
 public:
  static constexpr std::string_view kList = "training.link.list";
  static constexpr std::string_view kIdentity = "training.link.identity";
  static constexpr std::string_view kApprove = "training.link.approve";
  static constexpr std::string_view kRevoke = "training.link.revoke";
  static constexpr std::string_view kCheck = "training.link.check";

  explicit TrainingControllerLinkService(std::string db_path);

  // Nothing when the caller is an administrator, else the Unauthorized or
  // the Forbidden result.
  std::optional<ServiceResult> CheckAccess(const AuthCredentials& caller) const;

  // training.link.list
  ServiceResult List(const AuthCredentials& caller) const;
  // training.link.identity
  ServiceResult Identity(const AuthCredentials& caller) const;
  // training.link.approve: the approval of another controller.
  ServiceResult Approve(const AuthCredentials& caller, const nlohmann::json& approval) const;
  // training.link.revoke
  ServiceResult Revoke(const AuthCredentials& caller, const std::string& fingerprint) const;
  // training.link.check: asks the linked controller for its capabilities.
  ServiceResult Check(const AuthCredentials& caller, const std::string& fingerprint) const;

  // The result for an approval that is not valid JSON.
  static ServiceResult InvalidApproval();

 private:
  enum class Action { List, Identity, Approve, Revoke, Check };

  ServiceResult Run(const AuthCredentials& caller,
                    Action action,
                    const std::string& fingerprint,
                    const nlohmann::json& approval) const;

  std::string db_path_;
};

}  // namespace naim::controller
