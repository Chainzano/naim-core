#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"

namespace naim::controller {

// The Training uploads of the caller. Each operation authenticates the caller:
// an administrator or a Training operator may upload, and only the owner or an
// administrator may read or change an upload.
class TrainingUploadService final {
 public:
  static constexpr std::string_view kList = "training.upload.list";
  static constexpr std::string_view kCreate = "training.upload.create";
  static constexpr std::string_view kRead = "training.upload.read";
  static constexpr std::string_view kCancel = "training.upload.cancel";
  static constexpr std::string_view kCommand = "training.upload.command";

  explicit TrainingUploadService(std::string db_path);

  // Nothing when the caller may upload, else the Forbidden result.
  std::optional<ServiceResult> CheckAccess(const AuthCredentials& caller) const;

  // training.upload.list
  ServiceResult List(const AuthCredentials& caller) const;
  // training.upload.create
  ServiceResult Create(const AuthCredentials& caller, const nlohmann::json& body) const;
  // training.upload.read
  ServiceResult Read(const AuthCredentials& caller, const std::string& id) const;
  // training.upload.cancel
  ServiceResult Cancel(const AuthCredentials& caller, const std::string& id) const;
  // training.upload.command: an upload action, for example "complete".
  ServiceResult Command(const AuthCredentials& caller,
                        const std::string& id,
                        const std::string& action,
                        const nlohmann::json& body) const;

  // The result for an upload body that is not valid JSON.
  static ServiceResult IncompleteBody();

 private:
  enum class Action { List, Create, Read, Command };

  ServiceResult Run(const AuthCredentials& caller,
                    Action action,
                    const std::string& id,
                    const std::string& command,
                    const nlohmann::json& body) const;

  std::string db_path_;
};

}  // namespace naim::controller
