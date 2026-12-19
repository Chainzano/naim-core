#include "naim/api/mcp/mcp_key_tool_runner.h"

#include <utility>

namespace naim::controller {

McpKeyToolRunner::McpKeyToolRunner(McpToolCalls& calls, std::string secret,
                                   std::string remote_address)
    : calls_(calls), secret_(std::move(secret)), remote_address_(std::move(remote_address)) {}

nlohmann::json McpKeyToolRunner::Run(const std::string& tool, const nlohmann::json& arguments) {
  constexpr std::size_t kMaxResultBytes = 128 * 1024;
  const auto answer = calls_.Run(calls_.Authenticate(secret_), tool, arguments, remote_address_);
  auto data = nlohmann::json::parse(answer.body);
  auto text = answer.body;
  bool failed = answer.status_code >= 400 || data.value("status_code", 200) >= 400;
  if (text.size() > kMaxResultBytes) {
    data = {{"code", "result_too_large"},
            {"message", "Select JSON pointer fields and use a smaller page."}};
    text = data.dump();
    failed = true;
  }
  nlohmann::json content{{"type", "text"}, {"text", std::move(text)}};
  return {{"content", nlohmann::json::array({std::move(content)})},
          {"structuredContent", std::move(data)},
          {"isError", failed}};
}

}  // namespace naim::controller
