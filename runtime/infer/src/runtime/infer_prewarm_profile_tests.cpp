#include "naim/runtime/infer/runtime/infer_prewarm_profile.h"
#include <iostream>
#include <stdexcept>

int infer_prewarm_profile_tests() {
  using namespace naim::infer::prewarm_support;
  using nlohmann::json;
  auto expect = [](bool ok) { if (!ok) throw std::runtime_error("prewarm profile test failed"); };
  json profile = {{"version", 1}, {"requests", json::array({{
      {"path", "/v1/completions"}, {"body", {{"prompt", {15, 16}}, {"max_tokens", 32},
      {"model", "stale-model"}, {"stream", true}}}}})}};
  auto requests = BuildPrewarmRequests(profile, "active-model");
  expect(requests[0]["body"]["model"] == "active-model");
  expect(requests[0]["body"]["stream"] == false);
  expect(requests[0]["body"]["prompt"] == json::array({15, 16}));
  auto rejects = [&](json value) {
    bool rejected = false;
    try { BuildPrewarmRequests(value, "active-model"); }
    catch (const std::exception&) { rejected = true; }
    expect(rejected);
  };
  json chat = {{"version", 1}, {"requests", json::array({{
      {"path", "/v1/chat/completions"},
      {"body", {{"messages", json::array({{{"role", "user"}, {"content", "0"}}})},
                {"tools", json::array({{{"type", "function"}}})},
                {"tool_choice", "required"}, {"parallel_tool_calls", false},
                {"max_tokens", 8}}}}})}};
  expect(BuildPrewarmRequests(chat, "active-model")[0]["body"].contains("tools"));
  const auto plain = BuildPrewarmRequests(chat, "active-model", false)[0]["body"];
  expect(!plain.contains("tools") && !plain.contains("tool_choice") &&
         !plain.contains("parallel_tool_calls") && plain.contains("messages"));
  rejects(json::object());
  auto bad = profile; bad["requests"] = json::array(); rejects(bad);
  bad = profile; bad["requests"][0]["path"] = "/v1/admin/delete"; rejects(bad);
  bad = profile; bad["requests"][0]["body"]["max_tokens"] = 10000; rejects(bad);
  bad = profile; bad["requests"][0]["body"]["max_tokens"] = 0; rejects(bad);
  bad = profile; bad["requests"][0]["body"] = nullptr; rejects(bad);
  bad = profile; bad["requests"] = json::array();
  for (int i = 0; i < 17; ++i) bad["requests"].push_back(profile["requests"][0]);
  rejects(bad);
  json response = {{"choices", json::array({{{"text", "0"}}})},
                   {"usage", {{"completion_tokens", 32}}}};
  expect(IsSuccessfulPrewarmResponse(response));
  response["usage"]["completion_tokens"] = 0;
  expect(!IsSuccessfulPrewarmResponse(response));
  response["usage"]["completion_tokens"] = "32";
  expect(!IsSuccessfulPrewarmResponse(response));
  response.erase("usage");
  expect(!IsSuccessfulPrewarmResponse(response));
  expect(!IsSuccessfulPrewarmResponse({{"error", "not ready"}}));
  std::cout << "ok: inference-prewarm-profile\n";
  return 0;
}
