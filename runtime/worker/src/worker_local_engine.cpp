#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include "naim/runtime/worker/worker_engine_host.h"
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

#include "naim/runtime/worker/worker_job_plane.h"
#include "naim/runtime/worker/worker_plane_gateway.h"

namespace naim::worker {

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

sockaddr_in LoopbackAddress(int port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = htons(static_cast<uint16_t>(port));
  return address;
}

bool PortAvailable(int port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  const int reuse = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  const auto address = LoopbackAddress(port);
  const bool available = bind(fd, reinterpret_cast<const sockaddr*>(&address),
                              sizeof(address)) == 0;
  close(fd);
  return available;
}

bool EngineReady(int port) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return false;
  }
  const timeval timeout{0, 500000};
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
    close(fd);
    return false;
  }
#if defined(SO_NOSIGPIPE)
  const int no_sigpipe = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe,
                 sizeof(no_sigpipe)) != 0) {
    close(fd);
    return false;
  }
#endif
#ifdef MSG_NOSIGNAL
  constexpr int send_flags = MSG_NOSIGNAL;
#else
  constexpr int send_flags = 0;
#endif
  const auto address = LoopbackAddress(port);
  constexpr std::string_view request =
      "GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  bool ready = false;
  if (connect(fd, reinterpret_cast<const sockaddr*>(&address),
              sizeof(address)) == 0 &&
      send(fd, request.data(), request.size(), send_flags) ==
          static_cast<ssize_t>(request.size())) {
    char response[13];
    const auto count = recv(fd, response, sizeof(response), MSG_WAITALL);
    if (count == static_cast<ssize_t>(sizeof(response))) {
      const std::string_view status(response, sizeof(response));
      ready = status == "HTTP/1.1 200 " || status == "HTTP/1.0 200 ";
    }
  }
  close(fd);
  return ready;
}

class LocalEngineProcess final {
 public:
  LocalEngineProcess(std::vector<std::string> arguments, const std::string& gpu,
                     int stop_timeout_sec)
      : stop_timeout_sec_(std::max(1, stop_timeout_sec)) {
    std::vector<char*> argv;
    argv.reserve(arguments.size() + 1);
    for (auto& argument : arguments) {
      argv.push_back(argument.data());
    }
    argv.push_back(nullptr);

#ifdef __linux__
    const pid_t parent_pid = getpid();
#endif
    pid_ = fork();
    if (pid_ < 0) {
      throw std::runtime_error("could not start the local model engine");
    }
    if (pid_ == 0) {
#ifdef __linux__
      // Kill the engine if the worker dies before it can shut the engine down.
      if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent_pid) {
        _exit(127);
      }
#endif
      const rlimit no_core_dumps{0, 0};
      if (setenv("CUDA_VISIBLE_DEVICES", gpu.c_str(), 1) != 0 ||
          setrlimit(RLIMIT_CORE, &no_core_dumps) != 0) {
        _exit(127);
      }
      // Engine logs can contain customer request data.
      const int dev_null = open("/dev/null", O_RDWR);
      if (dev_null < 0 || dup2(dev_null, STDIN_FILENO) < 0 ||
          dup2(dev_null, STDOUT_FILENO) < 0 ||
          dup2(dev_null, STDERR_FILENO) < 0) {
        _exit(127);
      }
      if (dev_null > STDERR_FILENO) {
        close(dev_null);
      }
      execv(argv.front(), argv.data());
      _exit(127);
    }
  }

  LocalEngineProcess(const LocalEngineProcess&) = delete;
  LocalEngineProcess& operator=(const LocalEngineProcess&) = delete;

  ~LocalEngineProcess() { Stop(); }

  pid_t pid() const { return pid_; }

  bool Running() {
    if (pid_ <= 0) {
      return false;
    }
    int status = 0;
    const auto result = waitpid(pid_, &status, WNOHANG);
    if (result == 0 || (result < 0 && errno == EINTR)) {
      return true;
    }
    pid_ = -1;
    return false;
  }

  void Stop() {
    if (!Running()) {
      return;
    }
    kill(pid_, SIGTERM);
    const auto deadline =
        Clock::now() + std::chrono::seconds(stop_timeout_sec_);
    while (Running() && Clock::now() < deadline) {
      std::this_thread::sleep_for(50ms);
    }
    if (pid_ > 0) {
      kill(pid_, SIGKILL);
      while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {
      }
      pid_ = -1;
    }
  }

 private:
  int stop_timeout_sec_;
  pid_t pid_ = -1;
};

}  // namespace

int WorkerEngineHost::RunLocalWorker() {
  std::unique_ptr<WorkerJobPlane> plane;
  try {
    if (!config_.control_root.empty() ||
        config_.distributed_backend != "local") {
      throw std::runtime_error("llama-local requires standalone operation");
    }
    const bool job = !config_.job_plane_name.empty();
    const int max_port = job ? 65534 : 65535;
    if (config_.llama_http_port < 1 || config_.llama_http_port > max_port ||
        config_.model_alias.empty() || config_.llama_ctx_size < 1 ||
        !config_.gpu_device.starts_with("GPU-") ||
        config_.gpu_device.find(',') != std::string::npos) {
      throw std::runtime_error(
          "invalid llama-local GPU, HTTP port, model alias or context size");
    }
    if (job) {
      plane = std::make_unique<WorkerJobPlane>(config_);
    }
    status_service_.MarkStarting(config_, started_at_, std::nullopt);
    // Require one explicit file. The caller verifies its content before
    // startup.
    const std::filesystem::path configured_path(config_.model_path);
    if (!configured_path.is_absolute() ||
        !std::filesystem::is_regular_file(configured_path) ||
        configured_path.extension() != ".gguf") {
      throw std::runtime_error("llama-local requires an explicit GGUF file");
    }
    loaded_model_path_ = model_resolver_.ResolveModelPath(config_);
    if (!loaded_model_path_.has_value()) {
      throw std::runtime_error("could not resolve the local GGUF model");
    }
    const int engine_port = config_.llama_http_port + (job ? 1 : 0);
    if (!PortAvailable(config_.llama_http_port) ||
        (job && !PortAvailable(engine_port))) {
      throw std::runtime_error("the local inference port is unavailable");
    }
    LocalEngineProcess engine({config_.llama_server_bin,
                               "--model",
                               *loaded_model_path_,
                               "--alias",
                               config_.model_alias,
                               "--host",
                               "127.0.0.1",
                               "--port",
                               std::to_string(engine_port),
                               "--parallel",
                               "1",
                               "--ctx-size",
                               std::to_string(config_.llama_ctx_size),
                               "--device",
                               "CUDA0",
                               "--n-gpu-layers",
                               "all",
                               "--slots",
                               "--jinja",
                               "--chat-template-kwargs",
                               R"({"enable_thinking":false})"},
                              config_.gpu_device,
                              config_.graceful_stop_timeout_sec);

    std::unique_ptr<WorkerPlaneGateway> gateway;
    const auto deadline = Clock::now() + 5min;
    bool serving = false;
    int failed_probes = 0;
    while (!signal_service_.StopRequested()) {
      if (!engine.Running()) {
        throw std::runtime_error("the local model engine stopped");
      }
      if (EngineReady(engine_port)) {
        failed_probes = 0;
        if (!serving) {
          if (plane) {
            gateway = std::make_unique<WorkerPlaneGateway>(
                config_.llama_http_port, engine_port, config_.model_alias,
                config_.job_plane_self_test);
            gateway->Start();
            plane->MarkRunning();
          }
          std::cout << "[naim-workerd] local inference is ready" << std::endl;
        }
        serving = true;
        status_service_.MarkRunning(config_, started_at_, *loaded_model_path_,
                                    static_cast<int>(engine.pid()));
      } else if (serving) {
        if (++failed_probes >= 5) {
          throw std::runtime_error("the local model engine stopped responding");
        }
      } else if (Clock::now() >= deadline) {
        throw std::runtime_error("the local model engine did not become ready");
      }
      std::this_thread::sleep_for(serving ? 1s : 250ms);
    }
    gateway.reset();
    engine.Stop();
    if (plane) {
      plane->StopAndDelete();
    }
    status_service_.MarkStopped(config_, started_at_, loaded_model_path_);
    return 0;
  } catch (const std::exception&) {
    if (plane) {
      plane->StopAndDelete();
    }
    status_service_.MarkFailed(config_, started_at_, loaded_model_path_);
    throw;
  }
}

}  // namespace naim::worker
