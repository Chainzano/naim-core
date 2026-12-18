#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/control/auth/auth_credentials.h"
#include "naim/control/infra/service_result.h"

namespace naim::controller {

// The Training storage nodes: the storage policy of a node and the source file
// listings of a storage node. Only an administrator may read or change a
// storage policy. A listing needs a Training change to start and read access
// to read (TrainingAccess).
class TrainingStorageService final {
 public:
  static constexpr std::string_view kPolicyRead = "training.storage.policy.read";
  static constexpr std::string_view kPolicyUpdate = "training.storage.policy.update";
  static constexpr std::string_view kBrowse = "training.storage.browse";
  static constexpr std::string_view kListing = "training.storage.listing";

  explicit TrainingStorageService(std::string db_path);

  // training.storage.policy.read
  ServiceResult ReadPolicy(const AuthCredentials& caller, const std::string& node_name) const;
  // training.storage.policy.update
  ServiceResult UpdatePolicy(const AuthCredentials& caller,
                             const std::string& node_name,
                             const nlohmann::json& policy) const;
  // training.storage.browse: body fields node_name, relative_path and cursor.
  // The result is Accepted with the assignment of the listing.
  ServiceResult Browse(const AuthCredentials& caller, const nlohmann::json& body) const;
  // training.storage.listing: the state of a listing assignment.
  ServiceResult Listing(const AuthCredentials& caller, const std::string& listing_id) const;

 private:
  std::string db_path_;
};

}  // namespace naim::controller
