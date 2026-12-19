#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "naim/api/mcp/mcp_dispatch.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/operations/operation.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Runs the tools of one MCP request with the rights of its access key.
class McpToolCalls final {
 public:
  McpToolCalls(const std::string& database, McpDispatch dispatch);

  // The key of the secret. Throws McpKeyAuthenticationError.
  nlohmann::json Authenticate(const std::string& secret);
  // The arguments must agree with the schema of the tool (McpTools). Does not
  // throw.
  HttpResponse Run(const nlohmann::json& key, const std::string& tool,
                   const nlohmann::json& arguments, const std::string& remote_address);

 private:
  using Json = nlohmann::json;

  // One call of naim_read or naim_apply.
  struct Call {
    const Json& key;
    const operations::Operation& operation;
    Json arguments;
    Json options;
    // Empty for an operation that only reads.
    std::string request_id;

    std::string KeyId() const { return key.at("id"); }
    int Owner() const { return key.at("owner_user_id"); }
  };

  HttpResponse RunTool(const Json& key, const std::string& tool, const Json& arguments,
                       const std::string& remote_address);
  static Json Discover(const Json& key, const Json& arguments, bool description);
  HttpResponse RunOperation(const Call& call, const std::string& remote_address);
  HttpRequest Request(const Call& call, const std::string& remote_address) const;
  void CheckObjectOwner(const Call& call);
  bool OwnsRun(const std::string& id, int owner) const;
  bool OwnsJob(const std::string& id, int owner) const;
  static int RunOwner(const std::string& payload);
  // The refusal of a training start, or nullopt.
  std::optional<HttpResponse> CheckTraining(const Call& call, const HttpRequest& request);
  std::optional<HttpResponse> CheckCleanupBlocks(const Json& key, const Json& draft) const;
  // The answer of the same change before, or nullopt when the call has the
  // claim now.
  std::optional<HttpResponse> Claim(const Call& call);
  HttpResponse Perform(const Call& call, const HttpRequest& request);
  HttpResponse Finish(const Call& call, const HttpResponse& response);
  void KeepOwned(const Call& call, Json& result);
  // The output of a change without the data of the module.
  static Json Receipt(const Call& call, const Json& result, int status);

  naim::ControllerStore store_;
  McpKeys keys_;
  McpDispatch dispatch_;
};

}  // namespace naim::controller
