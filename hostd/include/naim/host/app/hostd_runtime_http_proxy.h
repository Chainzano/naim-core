#pragma once

#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

#include "naim/state/models.h"

namespace naim::hostd {

enum class HostdRuntimeProxyPolicy {
  Runtime,
  KnowledgeVault,
  Skills,
  WebGateway,
  Voice,
  VoiceMaker,
  App,
  SkillRunner,
  Office,
};

struct HostdRuntimeHttpResponse {
  int status_code = 502;
  std::string content_type = "application/json";
  std::string body;
  std::map<std::string, std::string> headers;
};

class HostdRuntimeHttpProxy final {
 public:
  // The file has the service token that a Knowledge Vault request needs.
  explicit HostdRuntimeHttpProxy(std::string knowledge_token_file);

  std::map<std::string, std::string> ParseProxyHeaders(
      const nlohmann::json& headers_json) const;
  // The runtime token never travels in the controller assignment: hostd
  // drops any Authorization header of the request and adds the token of the
  // `role` instance (skill runner or office) from the locally applied plane
  // state.
  static std::map<std::string, std::string> WithPlaneRuntimeToken(
      std::map<std::string, std::string> headers,
      const std::optional<naim::DesiredState>& local_state,
      naim::InstanceRole role);
  HostdRuntimeHttpResponse Send(
      const std::string& host, int port, const std::string& method,
      const std::string& path, const std::string& body,
      const std::map<std::string, std::string>& headers,
      HostdRuntimeProxyPolicy policy,
      const std::function<void(std::string_view)>& on_chunk = {},
      const std::string& authenticated_plane = {}) const;

 private:
  static std::string TrimAscii(std::string value);
  static std::string LowercaseAscii(std::string value);
  static bool IsLoopbackRuntimeHost(const std::string& host);
  static bool IsAllowedRuntimeProxyPath(
      const std::string& method,
      const std::string& path);
#ifdef NAIM_HOSTD_RUNTIME_HTTP_PROXY_TESTING
 public:
#endif
  static bool IsAllowedProxyPath(
      HostdRuntimeProxyPolicy policy,
      const std::string& method,
      const std::string& path);
  static std::string PolicyLabel(HostdRuntimeProxyPolicy policy);
#ifdef NAIM_HOSTD_RUNTIME_HTTP_PROXY_TESTING
 public:
#endif
  static bool HeaderValueContainsChunkedTransfer(const std::string& value);
  static std::string DecodeCompleteChunkedBody(const std::string& encoded);
  static HostdRuntimeHttpResponse ParseHttpResponse(const std::string& response_text);

 private:
  std::string knowledge_token_file_;
};

}  // namespace naim::hostd
