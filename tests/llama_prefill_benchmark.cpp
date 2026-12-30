// Real llama-server prefill benchmark through the production launch path.
//
// The batch sizes and every other llama-server argument come from the same
// code LlamaServerRuntime starts with: BuildLlamaServerArgs (prompt-cache
// policy, ModelAdapter family adaptation, speculative args) and
// ResolveLlamaServerArgs (prefill tiers + GPU memory preflight downgrade).
// The benchmark only forks the resulting command, fills almost the whole
// context (default 32768 tokens) with corpus text and reads the server's
// own timings, so a change to the launch path is measured as-is.
//
// The corpus comes from NAIM_PREFILL_BENCH_CORPUS (a text blob file) or,
// when unset, from the embedded paragraph below, repeated to fill the
// context. The prompt size is calibrated by a probe completion's
// timings.prompt_n (this build's /tokenize returns an empty array).
//
// Environment:
//   NAIM_PREFILL_BENCH_MODEL      GGUF model path (required; exit 77 if unset)
//   NAIM_LLAMA_SERVER_BIN         llama-server binary (default: PATH lookup)
//   NAIM_PREFILL_BENCH_CTX        context size (default 8192)
//   NAIM_PREFILL_BENCH_BATCHES    batch:ubatch pairs to compare, comma separated
//                                 (default 2048:512,2048:1024,4096:2048,4096:4096)
//                                 The first pair is the stock llama.cpp default;
//                                 speedups are measured against it.
//   NAIM_PREFILL_BENCH_THREADS    CPU threads (default: hardware concurrency)
//   NAIM_PREFILL_BENCH_GPU_LAYERS GPU layers (default 0)
//   NAIM_PREFILL_BENCH_FLAVOR     default or turboquant (default default)
//   NAIM_PREFILL_BENCH_CORPUS     text file to fill the context with
//   NAIM_PREFILL_BENCH_TEMPLATE_SOURCE
//                                 repo chat template used when the production
//                                 /runtime/infer/templates path is absent
//   NAIM_PREFILL_BENCH_PORT_BASE first port to try (default 18180)
//   NAIM_PREFILL_BENCH_RESERVE    tokens held back from the context
//                                 (default 256, for BOS and generation)
//
// Exit codes: 0 ok, 1 failure, 77 skipped (no model or no llama-server).

#include <arpa/inet.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <nlohmann/json.hpp>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "naim/runtime/infer/runtime/infer_runtime_types.h"
#include "naim/runtime/infer/runtime/llama_prefill_batch.h"
#include "naim/runtime/infer/runtime/llama_server_launch.h"

namespace {

namespace fs = std::filesystem;
using naim::infer::BuildLlamaServerArgs;
using naim::infer::LlamaPrefillBatch;
using naim::infer::ResolveLlamaServerArgs;
using naim::infer::RuntimeConfig;
using nlohmann::json;

const char* kEmbeddedCorpus =
    "Prefill is the first phase of autoregressive inference: the model "
    "evaluates the whole prompt in parallel, one layer at a time, before "
    "any token is generated. The work is a dense matrix multiplication "
    "between the prompt activations and the model weights, so it is "
    "memory-bandwidth bound at small batch sizes and compute bound at "
    "large ones. llama.cpp splits the prompt into physical chunks called "
    "ubatches; a larger ubatch reuses each weight tile for more tokens, "
    "which raises the arithmetic intensity and speeds the prompt phase "
    "up. The logical batch size caps how many prompt tokens one graph "
    "evaluation may carry. Raising both values therefore helps prefill "
    "throughput, but the larger activation buffers cost GPU memory, so "
    "the largest batch that fits is the one to use. Decode, by contrast, "
    "generates one token at a time and stays memory bound regardless of "
    "the batch size.";

std::string EnvOr(const char* name, const std::string& fallback) {
  const char* value = std::getenv(name);
  return value == nullptr || *value == '\0' ? fallback : std::string(value);
}

int EnvInt(const char* name, int fallback) {
  const std::string value = EnvOr(name, "");
  if (value.empty()) {
    return fallback;
  }
  try {
    return std::stoi(value);
  } catch (...) {
    throw std::runtime_error(std::string("invalid integer for ") + name + ": " + value);
  }
}

bool IsExecutablePath(const std::string& path) {
  return !path.empty() && access(path.c_str(), X_OK) == 0;
}

std::optional<std::string> FindInPath(const std::string& name) {
  const char* path = std::getenv("PATH");
  if (path == nullptr) {
    return std::nullopt;
  }
  std::string current(path);
  std::size_t start = 0;
  while (start <= current.size()) {
    const std::size_t comma = current.find(':', start);
    const std::string dir = current.substr(start, comma == std::string::npos
                                                  ? std::string::npos
                                                  : comma - start);
    if (!dir.empty() && IsExecutablePath((fs::path(dir) / name).string())) {
      return (fs::path(dir) / name).string();
    }
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }
  return std::nullopt;
}

std::string ReadFile(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("cannot open corpus file: " + path.string());
  }
  return std::string(std::istreambuf_iterator<char>(input),
                     std::istreambuf_iterator<char>());
}

int FreePortFrom(int requested) {
  // Any listener on the port means it is taken (for example by a running
  // controller); scan upward instead of failing on a bind error.
  for (int port = requested; port < requested + 20; ++port) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
      return requested;
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
    const bool occupied = connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0;
    close(fd);
    if (!occupied) {
      return port;
    }
  }
  return requested;
}

// The listening socket opens before the model is loaded, so readiness is
// the /health endpoint answering 200, not just a TCP connect.
bool HealthReady(int port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<std::uint16_t>(port));
  inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    close(fd);
    return false;
  }
  const char* request = "GET /health HTTP/1.0\r\nHost: 127.0.0.1\r\n\r\n";
  if (send(fd, request, std::strlen(request), 0) < 0) {
    close(fd);
    return false;
  }
  char buffer[256];
  const ssize_t received = recv(fd, buffer, sizeof(buffer), 0);
  close(fd);
  return received > 0 &&
         std::string(buffer, static_cast<std::size_t>(received)).find("\"status\":\"ok\"") !=
             std::string::npos;
}

void WaitReady(pid_t pid, int port, const fs::path& log_path) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
  while (std::chrono::steady_clock::now() < deadline) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) == pid) {
      throw std::runtime_error("llama-server exited during startup (see " + log_path.string() +
                               ")");
    }
    if (HealthReady(port)) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
  }
  throw std::runtime_error("timed out waiting for llama-server on port " + std::to_string(port) +
                           " (see " + log_path.string() + ")");
}

struct ServerHandle final {
  pid_t pid = -1;
  int port = 0;
  fs::path log_path;

  ~ServerHandle() { Stop(); }
  ServerHandle(const ServerHandle&) = delete;
  ServerHandle& operator=(const ServerHandle&) = delete;
  ServerHandle(ServerHandle&& other) noexcept
      : pid(other.pid), port(other.port), log_path(std::move(other.log_path)) {
    other.pid = -1;
  }
  ServerHandle& operator=(ServerHandle&& other) noexcept {
    if (this != &other) {
      Stop();
      pid = other.pid;
      port = other.port;
      log_path = std::move(other.log_path);
      other.pid = -1;
    }
    return *this;
  }
  ServerHandle() = default;
  ServerHandle(pid_t pid, int port, fs::path log_path)
      : pid(pid), port(port), log_path(std::move(log_path)) {}

  void Stop() {
    if (pid <= 0) {
      return;
    }
    kill(pid, SIGTERM);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    int status = 0;
    while (std::chrono::steady_clock::now() < deadline) {
      if (waitpid(pid, &status, WNOHANG) == pid) {
        pid = -1;
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    pid = -1;
  }
};

// Forks the command built by BuildLlamaServerArgs; argv[0] is the binary
// resolved by the production path (NAIM_LLAMA_SERVER_BIN).
ServerHandle StartServer(const std::vector<std::string>& args, int port) {
  fs::path log_path =
      fs::temp_directory_path() / ("naim-prefill-bench-" + std::to_string(port) + ".log");
  const pid_t pid = fork();
  if (pid < 0) {
    throw std::runtime_error("failed to fork llama-server");
  }
  if (pid == 0) {
    const int log_fd = open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (log_fd >= 0) {
      dup2(log_fd, STDOUT_FILENO);
      dup2(log_fd, STDERR_FILENO);
      if (log_fd > STDERR_FILENO) {
        close(log_fd);
      }
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& arg : args) {
      argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    execv(argv.front(), argv.data());
    _exit(127);
  }
  WaitReady(pid, port, log_path);
  return ServerHandle(pid, port, log_path);
}

std::size_t AppendChunk(char* ptr, std::size_t size, std::size_t nmemb, void* user_data) {
  *static_cast<std::string*>(user_data) += std::string_view(ptr, size * nmemb);
  return size * nmemb;
}

std::string PostJson(const std::string& url, const json& body) {
  std::string response;
  CURL* curl = curl_easy_init();
  if (curl == nullptr) {
    throw std::runtime_error("failed to initialize libcurl");
  }
  struct Guard {
    ~Guard() { curl_easy_cleanup(curl); }
    CURL* curl;
  } guard{curl};
  const std::string payload = body.dump();
  struct curl_slist* headers = nullptr;
  headers = curl_slist_append(headers, "Content-Type: application/json");
  curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl, CURLOPT_POST, 1L);
  curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.data());
  curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.size()));
  curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, &AppendChunk);
  curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl, CURLOPT_TIMEOUT, 600L);
  const CURLcode result = curl_easy_perform(curl);
  long http_code = 0;
  curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
  curl_slist_free_all(headers);
  if (result != CURLE_OK) {
    throw std::runtime_error(std::string("POST ") + url + " failed: " + curl_easy_strerror(result));
  }
  if (http_code != 200) {
    throw std::runtime_error("POST " + url + " returned HTTP " + std::to_string(http_code) +
                             ": " + response.substr(0, 300));
  }
  return response;
}

struct Timings {
  int prompt_n = 0;
  double prompt_ms = 0.0;
  double prompt_per_second = 0.0;
  double predicted_per_second = 0.0;
};

json RunCompletion(const ServerHandle& server, const std::string& prompt, int n_predict) {
  const json response = json::parse(PostJson(
      "http://127.0.0.1:" + std::to_string(server.port) + "/completion",
      json{{"prompt", prompt},
           {"n_predict", n_predict},
           {"temperature", 0.0},
           {"cache_prompt", false}}));
  if (!response.contains("timings") || !response.at("timings").is_object()) {
    throw std::runtime_error("completion response has no timings (see " + server.log_path.string() +
                             ")");
  }
  return response;
}

Timings ReadTimings(const json& response) {
  const json& timings = response.at("timings");
  return Timings{
      timings.value("prompt_n", 0),
      timings.value("prompt_ms", 0.0),
      timings.value("prompt_per_second", 0.0),
      timings.value("predicted_per_second", 0.0),
  };
}

std::vector<LlamaPrefillBatch> ParseTiers(const std::string& text) {
  std::vector<LlamaPrefillBatch> tiers;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t comma = text.find(',', start);
    const std::string item = text.substr(start, comma == std::string::npos
                                                  ? std::string::npos
                                                  : comma - start);
    if (!item.empty()) {
      const std::size_t colon = item.find(':');
      const int batch = std::stoi(item.substr(0, colon));
      const int ubatch = colon == std::string::npos ? batch : std::stoi(item.substr(colon + 1));
      if (batch <= 0 || ubatch <= 0 || ubatch > batch) {
        throw std::runtime_error("invalid batch pair (need 0 < ubatch <= batch): " + item);
      }
      tiers.push_back(LlamaPrefillBatch{batch, ubatch});
    }
    if (comma == std::string::npos) {
      break;
    }
    start = comma + 1;
  }
  if (tiers.empty()) {
    throw std::runtime_error("no batch pairs to benchmark");
  }
  return tiers;
}

// Fills the context with corpus text. A probe completion calibrates how many
// tokens one corpus copy costs for this tokenizer, so the full prompt lands
// just under ctx_size - reserve without depending on /tokenize.
std::string BuildPrompt(const ServerHandle& server, const std::string& corpus, int ctx_size,
                        int reserve) {
  const int target = std::max(1, ctx_size - reserve);
  const json probe = RunCompletion(server, corpus + corpus + corpus + corpus, 1);
  const int probe_tokens = ReadTimings(probe).prompt_n;
  const int tokens_per_copy = std::max(1, (probe_tokens - 1) / 4);
  if (tokens_per_copy > target) {
    const double fraction = static_cast<double>(target) / tokens_per_copy;
    return corpus.substr(0, static_cast<std::size_t>(corpus.size() * fraction));
  }
  std::string prompt;
  const int repeats = std::max(1, target / tokens_per_copy);
  prompt.reserve(corpus.size() * static_cast<std::size_t>(repeats));
  for (int i = 0; i < repeats; ++i) {
    prompt += corpus;
  }
  return prompt;
}

struct Row {
  LlamaPrefillBatch tier;
  Timings timings;
};

std::optional<std::string> FlagValue(const std::vector<std::string>& args,
                                     const std::string& flag) {
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == flag) {
      return args[i + 1];
    }
  }
  return std::nullopt;
}

}  // namespace

int main() {
  const std::string model = EnvOr("NAIM_PREFILL_BENCH_MODEL", "");
  if (model.empty() || !fs::is_regular_file(model)) {
    std::cerr << "llama-prefill-benchmark: skipped, set NAIM_PREFILL_BENCH_MODEL to a GGUF model\n";
    return 77;
  }
  std::string binary = EnvOr("NAIM_LLAMA_SERVER_BIN", "llama-server");
  if (!IsExecutablePath(binary)) {
    if (const auto found = FindInPath(binary); found.has_value()) {
      binary = *found;
    } else {
      std::cerr << "llama-prefill-benchmark: skipped, llama-server not found (set "
                   "NAIM_LLAMA_SERVER_BIN)\n";
      return 77;
    }
  }
  try {
    const int ctx_size = EnvInt("NAIM_PREFILL_BENCH_CTX", 8192);
    const int threads = EnvInt("NAIM_PREFILL_BENCH_THREADS",
                               static_cast<int>(std::thread::hardware_concurrency()) > 0
                                   ? static_cast<int>(std::thread::hardware_concurrency())
                                   : 4);
    const int gpu_layers = EnvInt("NAIM_PREFILL_BENCH_GPU_LAYERS", 0);
    const std::string flavor = EnvOr("NAIM_PREFILL_BENCH_FLAVOR", "default");
    const int reserve = EnvInt("NAIM_PREFILL_BENCH_RESERVE", 256);
    if (ctx_size <= reserve + 8) {
      throw std::runtime_error("NAIM_PREFILL_BENCH_CTX must exceed NAIM_PREFILL_BENCH_RESERVE");
    }
    const int port_base = EnvInt("NAIM_PREFILL_BENCH_PORT_BASE", 18180);
    const auto tiers = ParseTiers(EnvOr("NAIM_PREFILL_BENCH_BATCHES",
                                        "2048:512,2048:1024,4096:2048,4096:4096"));
    const std::string corpus_path = EnvOr("NAIM_PREFILL_BENCH_CORPUS", "");
    const std::string corpus = corpus_path.empty() ? std::string(kEmbeddedCorpus)
                                                   : ReadFile(corpus_path);
    if (corpus.empty()) {
      throw std::runtime_error("corpus text is empty");
    }
    // The production path resolver reads this variable; pin it to the binary
    // we just resolved so BuildLlamaServerArgs launches exactly this file.
    setenv("NAIM_LLAMA_SERVER_BIN", binary.c_str(), 1);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    struct CurlGuard {
      ~CurlGuard() { curl_global_cleanup(); }
    } curl_guard;

    // The same RuntimeConfig / active-model shape LlamaServerRuntime starts
    // with: one slot, prefix caching on, no speculative decoding.
    RuntimeConfig config;
    config.runtime_engine = "llama.cpp";
    config.runtime_flavor = flavor;
    config.llama_ctx_size = ctx_size;
    config.max_model_len = 0;
    config.max_num_seqs = 1;
    config.llama_threads = threads;
    config.llama_gpu_layers = gpu_layers;
    const bool turboquant = flavor == "turboquant";
    const std::string model_id = EnvOr("NAIM_PREFILL_BENCH_MODEL_ID", fs::path(model).stem().string());
    json active_model = {{"model_id", model_id},
                         {"served_model_name", model_id},
                         {"cached_runtime_model_path", model},
                         {"runtime_profile", "generic"}};
    // Outside the infer container the production chat-template path does not
    // exist. Point the same llama_args override a runtime profile would use
    // at the repo copy instead; inside a container the path is used as-is.
    const fs::path production_template("/runtime/infer/templates/google-gemma-4.jinja");
    if (!fs::exists(production_template)) {
      std::string source = EnvOr("NAIM_PREFILL_BENCH_TEMPLATE_SOURCE", "");
      if (source.empty()) {
#ifdef NAIM_SOURCE_DIR
        source = std::string(NAIM_SOURCE_DIR) +
                 "/runtime/infer/templates/google-gemma-4.jinja";
#endif
      }
      if (!source.empty() && fs::is_regular_file(source)) {
        active_model["llama_args"] = json::array({"--chat-template-file", source});
        std::cerr << "llama-prefill-benchmark: using repo chat template " << source
                  << " (production path missing)\n";
      }
    }

    std::string prompt;
    std::vector<Row> rows;
    for (std::size_t index = 0; index < tiers.size(); ++index) {
      const int port = FreePortFrom(port_base + static_cast<int>(index));
      config.llama_port = port;
      const auto args = BuildLlamaServerArgs(config, active_model, model, turboquant, tiers[index]);
      ServerHandle server = StartServer(args, port);
      if (prompt.empty()) {
        prompt = BuildPrompt(server, corpus, ctx_size, reserve);
      }
      const Timings timings = ReadTimings(RunCompletion(server, prompt, 8));
      if (timings.prompt_n <= 0 || timings.prompt_ms <= 0.0 || timings.prompt_per_second <= 0.0) {
        throw std::runtime_error("bad prefill timings for batch " +
                                 std::to_string(tiers[index].batch_size) + ":" +
                                 std::to_string(tiers[index].ubatch_size) + " (see " +
                                 server.log_path.string() + ")");
      }
      rows.push_back(Row{tiers[index], timings});
      std::cerr << "llama-prefill-benchmark: batch " << tiers[index].batch_size << "/"
                << tiers[index].ubatch_size << " done, " << timings.prompt_n
                << " prompt tokens\n";
    }

    // What production itself would launch on this machine: the tier loop
    // with the GPU memory preflight, over the same adapted arguments.
    const auto auto_args = ResolveLlamaServerArgs(config, active_model, model, turboquant);
    const auto auto_batch = FlagValue(auto_args, "--batch-size");
    const auto auto_ubatch = FlagValue(auto_args, "--ubatch-size");

    std::cout << "llama-prefill-benchmark (real llama-server via BuildLlamaServerArgs, cold prefill)\n"
              << "  model: " << model << ", ctx: " << ctx_size << ", threads: " << threads
              << ", gpu_layers: " << gpu_layers << ", flavor: " << flavor << "\n"
              << "  production auto-selection (preflight): batch "
              << auto_batch.value_or("?") << " / ubatch " << auto_ubatch.value_or("?") << "\n\n";
    std::cout << "  batch/ubatch | prompt tokens | prefill ms | prefill tok/s | speedup vs first | decode tok/s\n";
    const double peak = rows.empty() ? 1.0
                                     : std::max_element(rows.begin(), rows.end(),
                                                        [](const Row& a, const Row& b) {
                                                          return a.timings.prompt_per_second <
                                                                 b.timings.prompt_per_second;
                                                        })
                                           ->timings.prompt_per_second;
    for (std::size_t i = 0; i < rows.size(); ++i) {
      const Row& row = rows[i];
      const double speedup = rows.front().timings.prompt_per_second > 0.0
                                 ? row.timings.prompt_per_second /
                                       rows.front().timings.prompt_per_second
                                 : 1.0;
      const int bars = peak > 0.0 ? static_cast<int>(40.0 * row.timings.prompt_per_second / peak) : 0;
      std::cout << "  " << row.tier.batch_size << "/" << row.tier.ubatch_size << "\t| "
                << row.timings.prompt_n << "\t| " << row.timings.prompt_ms << "\t| "
                << static_cast<long long>(row.timings.prompt_per_second) << "\t| x" << speedup
                << "\t\t| " << static_cast<long long>(row.timings.predicted_per_second) << "\t| "
                << std::string(bars, '#') << "\n";
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "llama-prefill-benchmark: " << error.what() << "\n";
    return 1;
  }
}
