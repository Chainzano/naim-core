#include "devtool/http_client.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {

using naim::devtool::HttpRequest;
using naim::devtool::HttpResponse;
using nlohmann::json;

struct RunStats {
  int requests = 0;
  int prompt_tokens = 0;
  int completion_tokens = 0;
  int total_tokens = 0;
  int failures = 0;
};

struct CommandResult {
  int exit_code = 0;
  std::string output;
};

std::string RequireValue(
    const std::map<std::string, std::string>& options,
    const std::string& key) {
  const auto it = options.find(key);
  if (it == options.end() || it->second.empty()) {
    throw std::runtime_error("missing required option --" + key);
  }
  return it->second;
}

std::optional<std::string> OptionalValue(
    const std::map<std::string, std::string>& options,
    const std::string& key) {
  const auto it = options.find(key);
  if (it == options.end()) {
    return std::nullopt;
  }
  return it->second;
}

bool FlagEnabled(
    const std::map<std::string, std::string>& options,
    const std::string& key) {
  const auto value = OptionalValue(options, key);
  if (!value.has_value()) {
    return false;
  }
  return value.value() != "no" && value.value() != "false" && value.value() != "0";
}

std::vector<std::string> ParseList(const std::string& value) {
  std::vector<std::string> items;
  std::string current;
  std::istringstream stream(value);
  while (std::getline(stream, current, ',')) {
    if (!current.empty()) {
      items.push_back(current);
    }
  }
  return items;
}

void WriteJsonFile(const std::filesystem::path& path, const json& value) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path);
  if (!output) {
    throw std::runtime_error("failed to write " + path.string());
  }
  output << value.dump(2) << '\n';
}

int ParseInt(const std::string& value) {
  return std::stoi(value);
}

std::string ShellEscape(const std::string& value) {
  std::string escaped = "'";
  for (const char ch : value) {
    if (ch == '\'') {
      escaped += "'\\''";
    } else {
      escaped.push_back(ch);
    }
  }
  escaped.push_back('\'');
  return escaped;
}

CommandResult RunCommandCapture(const std::string& command) {
  std::array<char, 4096> buffer{};
  std::string output;
  FILE* pipe = ::popen(command.c_str(), "r");
  if (pipe == nullptr) {
    throw std::runtime_error("failed to execute command");
  }
  while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe) != nullptr) {
    output.append(buffer.data());
  }
  const int status = ::pclose(pipe);
  CommandResult result;
  result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : status;
  result.output = std::move(output);
  return result;
}

void AssertTrue(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

json ParseJsonBody(const HttpResponse& response) {
  if (response.body.empty()) {
    return nullptr;
  }
  return json::parse(response.body);
}

json PerformJsonRequest(
    const std::string& method,
    const std::string& url,
    const json& payload,
    int timeout_seconds,
    HttpResponse* response_out = nullptr) {
  HttpRequest request;
  request.method = method;
  request.url = url;
  request.timeout_seconds = timeout_seconds;
  if (!payload.is_null()) {
    request.body = payload.dump();
    request.headers["Content-Type"] = "application/json";
  }
  HttpResponse response = naim::devtool::PerformHttpRequest(request);
  if (response_out != nullptr) {
    *response_out = response;
  }
  return ParseJsonBody(response);
}

std::string BuildPrompt(
    const std::string& base_prompt,
    int request_index,
    bool unique_prompts) {
  if (!unique_prompts) {
    return base_prompt;
  }
  return base_prompt + "\n\nUnique request marker: " + std::to_string(request_index) +
         ".\nUse the marker only as context disambiguation and do not mention it in the answer.";
}

void ExecuteBenchmark(
    const std::vector<std::string>& base_urls,
    const std::string& request_path,
    const std::string& model,
    const std::string& prompt,
    int max_tokens,
    int concurrency,
    int requests_per_worker,
    int timeout_seconds,
    bool unique_prompts) {
  RunStats stats;
  std::mutex stats_mutex;
  std::mutex index_mutex;
  int next_request_index = 0;
  const auto started_at = std::chrono::steady_clock::now();
  std::vector<std::thread> threads;

  auto worker = [&]() {
    RunStats local;
    for (int request_count = 0; request_count < requests_per_worker; ++request_count) {
      int request_index = 0;
      {
        std::scoped_lock lock(index_mutex);
        request_index = next_request_index++;
      }
      const std::string base_url =
          base_urls[static_cast<std::size_t>(request_index) % base_urls.size()];
      const std::string request_prompt = BuildPrompt(prompt, request_index, unique_prompts);
      const json payload = {
          {"model", model},
          {"messages", json::array({{{"role", "user"}, {"content", request_prompt}}})},
          {"max_tokens", max_tokens},
      };
      try {
        HttpResponse response;
        const json body = PerformJsonRequest(
            "POST", base_url + request_path, payload, timeout_seconds, &response);
        if (response.status_code != 200) {
          ++local.failures;
          continue;
        }
        const json usage = body.value("usage", json::object());
        ++local.requests;
        local.prompt_tokens += usage.value("prompt_tokens", 0);
        local.completion_tokens += usage.value("completion_tokens", 0);
        local.total_tokens += usage.value("total_tokens", 0);
      } catch (...) {
        ++local.failures;
      }
    }
    std::scoped_lock lock(stats_mutex);
    stats.requests += local.requests;
    stats.prompt_tokens += local.prompt_tokens;
    stats.completion_tokens += local.completion_tokens;
    stats.total_tokens += local.total_tokens;
    stats.failures += local.failures;
  };

  for (int thread_index = 0; thread_index < std::max(1, concurrency); ++thread_index) {
    threads.emplace_back(worker);
  }
  for (auto& thread : threads) {
    thread.join();
  }

  const auto finished_at = std::chrono::steady_clock::now();
  const double elapsed_seconds = std::max(
      0.001,
      std::chrono::duration_cast<std::chrono::milliseconds>(finished_at - started_at).count() /
          1000.0);

  const json report = {
      {"base_urls", base_urls},
      {"model", model},
      {"concurrency", concurrency},
      {"requests_per_worker", requests_per_worker},
      {"unique_prompts", unique_prompts},
      {"elapsed_sec", std::round(elapsed_seconds * 1000.0) / 1000.0},
      {"successful_requests", stats.requests},
      {"failed_requests", stats.failures},
      {"prompt_tokens", stats.prompt_tokens},
      {"completion_tokens", stats.completion_tokens},
      {"total_tokens", stats.total_tokens},
      {"aggregate_tokens_per_sec", std::round((stats.total_tokens / elapsed_seconds) * 1000.0) / 1000.0},
      {"aggregate_completion_tokens_per_sec",
       std::round((stats.completion_tokens / elapsed_seconds) * 1000.0) / 1000.0},
  };
  std::cout << report.dump(2) << '\n';
  if (stats.requests <= 0) {
    throw std::runtime_error("benchmark completed with zero successful requests");
  }
}

std::vector<std::pair<std::string, std::string>> ParseSseEvents(const std::string& body) {
  std::vector<std::pair<std::string, std::string>> events;
  std::istringstream stream(body);
  std::string line;
  std::string event_name;
  std::vector<std::string> data_lines;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.starts_with("event: ")) {
      event_name = line.substr(7);
    } else if (line.starts_with("data: ")) {
      data_lines.push_back(line.substr(6));
    } else if (line.empty()) {
      std::ostringstream data;
      for (std::size_t index = 0; index < data_lines.size(); ++index) {
        if (index > 0) {
          data << '\n';
        }
        data << data_lines[index];
      }
      events.emplace_back(event_name, data.str());
      event_name.clear();
      data_lines.clear();
    }
  }
  if (!event_name.empty() || !data_lines.empty()) {
    std::ostringstream data;
    for (std::size_t index = 0; index < data_lines.size(); ++index) {
      if (index > 0) {
        data << '\n';
      }
      data << data_lines[index];
    }
    events.emplace_back(event_name, data.str());
  }
  return events;
}

void AssertErrorEnvelope(const json& payload, const std::optional<std::string>& expected_code) {
  AssertTrue(payload.is_object(), "expected JSON object error payload");
  AssertTrue(payload.value("status", std::string()) == "error", "expected status=error");
  AssertTrue(payload.contains("error") && payload.at("error").is_object(), "expected error object");
  AssertTrue(payload.contains("request_id") && payload.at("request_id").is_string() &&
                 !payload.at("request_id").get<std::string>().empty(),
             "expected request_id");
  if (expected_code.has_value()) {
    AssertTrue(
        payload.at("error").value("code", std::string()) == *expected_code,
        "unexpected error.code");
  }
}

std::string WriteTempConfig(const json& payload) {
  const auto temp_dir = std::filesystem::temp_directory_path();
  const auto file_path =
      temp_dir / ("naim-devtool-maglev-" + std::to_string(::getpid()) + ".json");
  WriteJsonFile(file_path, payload);
  return file_path.string();
}

std::string MaybeRunMaglev(
    const std::string& controller_url,
    const std::string& plane_name,
    const std::string& maglev_repo) {
  const std::filesystem::path binary = std::filesystem::path(maglev_repo) / "target" /
                                       "linux-x64" / "debug" / "maglev";
  if (!std::filesystem::is_regular_file(binary)) {
    return "skipped: maglev binary not found";
  }
  const json config = {
      {"defaultBackendMode", "openai_compat"},
      {"defaultOpenAiCompatProfile", "naim-node-contract"},
      {"openaiCompat",
       {
           {"requestTimeoutMs", 120000},
           {"structuredRequestTimeoutMs", 180000},
           {"chatResponseProfile", {{"temperature", 0.2}, {"maxTokens", 128}}},
           {"jsonResponseProfile", {{"temperature", 0.2}, {"maxTokens", json::array({512, 1024})}}},
           {"promptProfiles",
            {
                {"chat", {{"systemPrompt", "Reply directly and briefly."}}},
                {"taskPlan",
                 {{"systemPrompt",
                   "Return JSON only. Schema: {\"summary\":string,\"steps\":[]}. No markdown."}}},
                {"edit", {{"systemPrompt", "Return JSON only. Schema: []. No markdown."}}},
                {"commit",
                 {{"systemPrompt", "Return JSON only. Schema: {\"title\":string,\"body\":string|null}."}}},
                {"deploy",
                 {{"systemPrompt",
                   "Return JSON only. Schema: {\"host\":string,\"repoPath\":string,\"branch\":string,"
                   "\"restartCommand\":string|null}."}}},
                {"status", {{"systemPrompt", "Return JSON only. Schema: {\"message\":string}."}}},
                {"repair", {{"systemPrompt", "Repair malformed JSON. Return JSON only."}}},
            }},
       }},
      {"openaiCompatProfiles",
       {{"naim-node-contract",
         {{"apiBaseUrl", controller_url + "/api/v1/planes/" + plane_name + "/interaction"},
          {"model", plane_name},
          {"chatModel", plane_name}}}}},
  };
  const std::string config_path = WriteTempConfig(config);
  const std::string command =
      "cd " + ShellEscape(maglev_repo) + " && " + ShellEscape(binary.string()) +
      " --config-file " + ShellEscape(config_path) +
      " --endpoint-profile naim-node-contract --task " +
      ShellEscape("Какая модель сейчас активна?");
  const CommandResult result = RunCommandCapture(command);
  std::filesystem::remove(config_path);
  AssertTrue(result.exit_code == 0, "maglev smoke failed:\n" + result.output);
  AssertTrue(!result.output.empty(), "maglev smoke returned empty output");
  return "ok";
}

void CommandBenchmarkOpenAiMultiBase(const std::map<std::string, std::string>& options) {
  ExecuteBenchmark(
      ParseList(RequireValue(options, "base-urls")),
      "/v1/chat/completions",
      RequireValue(options, "model"),
      OptionalValue(options, "prompt")
          .value_or("Reply with a concise paragraph about throughput benchmarking."),
      ParseInt(OptionalValue(options, "max-tokens").value_or("128")),
      ParseInt(OptionalValue(options, "concurrency").value_or("4")),
      ParseInt(OptionalValue(options, "requests-per-worker").value_or("4")),
      ParseInt(OptionalValue(options, "timeout").value_or("600")),
      FlagEnabled(options, "unique-prompts"));
}

void CommandBenchmarkDataParallelThroughput(const std::map<std::string, std::string>& options) {
  const std::string controller = RequireValue(options, "controller");
  const std::string plane = RequireValue(options, "plane");
  const std::string url =
      controller.substr(controller.size() - 1) == "/"
          ? controller + "api/v1/planes/" + plane + "/interaction"
          : controller + "/api/v1/planes/" + plane + "/interaction";
  ExecuteBenchmark(
      {url},
      std::string(),
      RequireValue(options, "model"),
      OptionalValue(options, "prompt")
          .value_or("Reply with a concise paragraph about throughput benchmarking."),
      ParseInt(OptionalValue(options, "max-tokens").value_or("128")),
      ParseInt(OptionalValue(options, "concurrency").value_or("4")),
      ParseInt(OptionalValue(options, "requests-per-worker").value_or("4")),
      ParseInt(OptionalValue(options, "timeout").value_or("600")),
      false);
}

void CommandBenchmarkDataParallelDiagnostic(const std::map<std::string, std::string>& options) {
  const std::string controller = RequireValue(options, "controller");
  const std::string plane = RequireValue(options, "plane");
  const std::string url =
      controller.substr(controller.size() - 1) == "/"
          ? controller + "api/v1/planes/" + plane + "/interaction"
          : controller + "/api/v1/planes/" + plane + "/interaction";
  ExecuteBenchmark(
      {url},
      std::string(),
      RequireValue(options, "model"),
      OptionalValue(options, "prompt")
          .value_or("Reply with a concise paragraph about throughput benchmarking."),
      ParseInt(OptionalValue(options, "max-tokens").value_or("128")),
      ParseInt(OptionalValue(options, "concurrency").value_or("4")),
      ParseInt(OptionalValue(options, "requests-per-worker").value_or("4")),
      ParseInt(OptionalValue(options, "timeout").value_or("600")),
      FlagEnabled(options, "unique-prompts"));
}

void CommandCheckExternalInferenceContract(const std::map<std::string, std::string>& options) {
  const std::string controller_url =
      OptionalValue(options, "controller-url").value_or("http://127.0.0.1:18080");
  const std::string plane = RequireValue(options, "plane");
  const auto compute_plane = OptionalValue(options, "compute-plane");
  const auto maglev_repo = OptionalValue(options, "maglev-repo");

  const std::string status_url =
      controller_url + "/api/v1/planes/" + plane + "/interaction/status";
  const std::string models_url =
      controller_url + "/api/v1/planes/" + plane + "/interaction/models";
  const std::string chat_url =
      controller_url + "/api/v1/planes/" + plane + "/interaction/chat/completions";
  const std::string stream_url =
      controller_url + "/api/v1/planes/" + plane + "/interaction/chat/completions/stream";

  HttpResponse response;
  json payload = PerformJsonRequest("GET", status_url, nullptr, 60, &response);
  AssertTrue(response.status_code == 200, "status endpoint failed");
  AssertTrue(payload.contains("ready"), "status missing ready");
  AssertTrue(payload.contains("degraded"), "status missing degraded");
  AssertTrue(payload.contains("reason") && payload.at("reason").is_string() &&
                 !payload.at("reason").get<std::string>().empty(),
             "status missing reason");
  AssertTrue(payload.contains("request_id"), "status missing request_id");
  AssertTrue(payload.contains("naim") && payload.at("naim").is_object(), "status missing naim metadata");
  AssertTrue(
      response.headers.find("x-naim-request-id") != response.headers.end(),
      "status header missing request id");

  payload = PerformJsonRequest("GET", models_url, nullptr, 60, &response);
  AssertTrue(response.status_code == 200, "models endpoint failed");
  AssertTrue(payload.contains("data") && payload.at("data").is_array(), "models payload missing data list");
  AssertTrue(payload.contains("request_id"), "models missing request_id");
  AssertTrue(payload.contains("naim") && payload.at("naim").is_object(), "models missing naim metadata");
  AssertTrue(
      response.headers.find("x-naim-request-id") != response.headers.end(),
      "models header missing request id");
  const std::string active_model = payload.at("data").at(0).at("id").get<std::string>();

  payload = PerformJsonRequest(
      "POST",
      chat_url,
      json{{"model", active_model},
           {"messages",
            json::array({{{"role", "user"},
                          {"content", "Назови активную модель одним коротким предложением."}}})}},
      180,
      &response);
  AssertTrue(response.status_code == 200, "chat completion failed");
  AssertTrue(payload.contains("request_id"), "chat missing request_id");
  AssertTrue(payload.contains("session") && payload.at("session").is_object(), "chat missing session metadata");
  AssertTrue(payload.contains("naim") && payload.at("naim").is_object(), "chat missing naim metadata");
  AssertTrue(payload.contains("choices") && !payload.at("choices").empty(), "chat missing choices");
  AssertTrue(
      response.headers.find("x-naim-request-id") != response.headers.end(),
      "chat header missing request id");

  payload = PerformJsonRequest(
      "POST",
      chat_url,
      json{{"model", active_model + "-mismatch"},
           {"messages", json::array({{{"role", "user"}, {"content", "Hi"}}})}},
      60,
      &response);
  AssertTrue(response.status_code == 409, "model mismatch expected 409");
  AssertErrorEnvelope(payload, "model_mismatch");

  HttpRequest stream_request;
  stream_request.method = "POST";
  stream_request.url = stream_url;
  stream_request.timeout_seconds = 180;
  stream_request.headers["Content-Type"] = "application/json";
  stream_request.headers["Accept"] = "text/event-stream";
  stream_request.body = json{
      {"messages", json::array({{{"role", "user"}, {"content", "Кратко объясни, что ты умеешь."}}})}}
                            .dump();
  response = naim::devtool::PerformHttpRequest(stream_request);
  const auto events = ParseSseEvents(response.body);
  std::vector<std::string> event_names;
  for (const auto& event : events) {
    if (!event.first.empty()) {
      event_names.push_back(event.first);
    }
  }
  AssertTrue(
      std::find(event_names.begin(), event_names.end(), "session_started") != event_names.end(),
      "stream missing session_started");
  AssertTrue(
      std::find(event_names.begin(), event_names.end(), "segment_started") != event_names.end(),
      "stream missing segment_started");
  AssertTrue(std::find(event_names.begin(), event_names.end(), "delta") != event_names.end(), "stream missing delta");
  std::string streamed_text;
  for (const auto& [event_name, data] : events) {
    if (event_name != "delta" || data.empty()) {
      continue;
    }
    const auto delta_payload = json::parse(data, nullptr, false);
    if (delta_payload.is_object() && delta_payload.contains("delta") &&
        delta_payload.at("delta").is_string()) {
      streamed_text += delta_payload.at("delta").get<std::string>();
    }
  }
  AssertTrue(!streamed_text.empty(), "stream delta events missing visible text");
  AssertTrue(
      std::find(event_names.begin(), event_names.end(), "session_complete") != event_names.end() ||
          std::find(event_names.begin(), event_names.end(), "session_failed") != event_names.end(),
      "stream missing terminal session event");
  AssertTrue(!events.empty() && events.back().second == "[DONE]", "stream missing DONE marker");

  payload = PerformJsonRequest(
      "POST",
      chat_url,
      json{{"messages",
            json::array({{{"role", "user"}, {"content", "Return exactly {\"message\":\"ok\"}."}}})},
           {"response_format", {{"type", "json_object"}}}},
      180,
      &response);
  AssertTrue(response.status_code == 200, "structured output request failed");
  AssertTrue(
      payload.value("structured_output", json::object()).value("valid", false),
      "structured output not marked valid");
  AssertTrue(
      payload.value("structured_output", json::object()).contains("json") &&
          payload.at("structured_output").at("json").is_object(),
      "structured output missing parsed json");

  payload = PerformJsonRequest(
      "POST",
      chat_url,
      json{{"messages", json::array({{{"role", "user"}, {"content", "Hi"}}})},
           {"response_format", {{"type", "xml"}}}},
      60,
      &response);
  AssertTrue(response.status_code == 400, "unsupported response_format expected 400");
  AssertErrorEnvelope(payload, "unsupported_response_format");

  payload = PerformJsonRequest(
      "POST",
      chat_url,
      json{{"messages", json::array({{{"role", "user"}, {"content", "Hi"}}})},
           {"tools", json::array({{{"type", "function"},
                                    {"function", {{"name", ""}, {"parameters", json::object()}}}}})}},
      60,
      &response);
  AssertTrue(response.status_code == 400, "malformed tools expected 400");
  AssertErrorEnvelope(payload, "malformed_request");

  payload = PerformJsonRequest(
      "POST",
      controller_url + "/api/v1/planes/does-not-exist/interaction/chat/completions",
      json{{"messages", json::array({{{"role", "user"}, {"content", "Hi"}}})}},
      60,
      &response);
  AssertTrue(response.status_code == 404, "unknown plane expected 404");
  AssertTrue(
      response.headers.find("x-naim-request-id") != response.headers.end(),
      "unknown plane response missing request id header");
  AssertErrorEnvelope(payload, "plane_not_found");

  if (compute_plane.has_value()) {
    payload = PerformJsonRequest(
        "POST",
        controller_url + "/api/v1/planes/" + *compute_plane + "/interaction/chat/completions",
        json{{"messages", json::array({{{"role", "user"}, {"content", "Hi"}}})}},
        60,
        &response);
    AssertTrue(response.status_code == 409, "compute plane expected 409");
    AssertErrorEnvelope(payload, "interaction_disabled");
  }

  if (maglev_repo.has_value() && !maglev_repo->empty()) {
    std::cout << "maglev_smoke=" << MaybeRunMaglev(controller_url, plane, *maglev_repo) << '\n';
  }

  std::cout << "external inference contract checks: ok\n";
}

std::pair<std::string, std::map<std::string, std::string>> ParseArgs(int argc, char** argv) {
  if (argc < 2) {
    throw std::runtime_error("missing command");
  }
  const std::string command = argv[1];
  std::map<std::string, std::string> options;
  for (int index = 2; index < argc; ++index) {
    std::string arg = argv[index];
    if (!arg.starts_with("--")) {
      throw std::runtime_error("unexpected argument: " + arg);
    }
    arg.erase(0, 2);
    std::string value = "yes";
    const std::size_t separator = arg.find('=');
    if (separator != std::string::npos) {
      value = arg.substr(separator + 1);
      arg = arg.substr(0, separator);
    } else if (index + 1 < argc && !std::string_view(argv[index + 1]).starts_with("--")) {
      value = argv[++index];
    }
    options[arg] = value;
  }
  return {command, options};
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const auto [command, options] = ParseArgs(argc, argv);
    if (command == "benchmark-openai-multi-base") {
      CommandBenchmarkOpenAiMultiBase(options);
      return 0;
    }
    if (command == "benchmark-data-parallel-throughput") {
      CommandBenchmarkDataParallelThroughput(options);
      return 0;
    }
    if (command == "benchmark-data-parallel-diagnostic") {
      CommandBenchmarkDataParallelDiagnostic(options);
      return 0;
    }
    if (command == "check-external-inference-contract") {
      CommandCheckExternalInferenceContract(options);
      return 0;
    }
    throw std::runtime_error("unknown command: " + command);
  } catch (const std::exception& error) {
    std::cerr << "naim-devtool: " << error.what() << '\n';
    return 1;
  }
}
