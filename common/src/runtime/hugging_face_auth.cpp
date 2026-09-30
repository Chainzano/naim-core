#include "naim/runtime/hugging_face_auth.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace naim {
namespace {

std::filesystem::path AuthHome() {
  const char *home = std::getenv("HF_HOME");
  if (home == nullptr || *home == '\0') {
    throw std::runtime_error("HF_HOME is not configured for this NAIM service");
  }
  return std::filesystem::path(home);
}

std::string ConfiguredPath(const char *name, const char *fallback) {
  const char *value = std::getenv(name);
  return value != nullptr && *value != '\0' ? value : fallback;
}

} // namespace

std::string StoreHuggingFaceToken(const std::string &token) {
  if (token.size() < 20 || token.size() > 4096 || token.rfind("hf_", 0) != 0 ||
      token.find_first_of("\r\n") != std::string::npos ||
      token.find('\0') != std::string::npos) {
    throw std::invalid_argument(
        "a valid Hugging Face access token is required");
  }
  (void)AuthHome();
#if defined(_WIN32)
  throw std::runtime_error("Hugging Face UI login requires a Unix host");
#else
  std::FILE *token_input = std::tmpfile();
  if (token_input == nullptr ||
      std::fwrite(token.data(), 1, token.size(), token_input) != token.size() ||
      std::fflush(token_input) != 0 ||
      std::fseek(token_input, 0, SEEK_SET) != 0) {
    if (token_input != nullptr) {
      std::fclose(token_input);
    }
    throw std::runtime_error("failed to stage Hugging Face validation input");
  }
  int output_pipe[2];
  if (pipe(output_pipe) != 0) {
    std::fclose(token_input);
    throw std::runtime_error("failed to open Hugging Face output pipe");
  }
  const std::string python =
      ConfiguredPath("NAIM_HF_PYTHON_PATH", "/opt/naim/huggingface/bin/python");
  const std::string script = ConfiguredPath(
      "NAIM_HF_AUTH_SCRIPT", "/runtime/common/hugging_face_auth.py");
  const pid_t child = fork();
  if (child < 0) {
    std::fclose(token_input);
    close(output_pipe[0]);
    close(output_pipe[1]);
    throw std::runtime_error("failed to start Hugging Face validation");
  }
  if (child == 0) {
    close(output_pipe[0]);
    const int null_fd = open("/dev/null", O_WRONLY);
    if (dup2(fileno(token_input), STDIN_FILENO) < 0 ||
        dup2(output_pipe[1], STDOUT_FILENO) < 0 || null_fd < 0 ||
        dup2(null_fd, STDERR_FILENO) < 0) {
      _exit(127);
    }
    std::fclose(token_input);
    close(output_pipe[1]);
    close(null_fd);
    execl(python.c_str(), python.c_str(), script.c_str(), nullptr);
    _exit(127);
  }
  std::fclose(token_input);
  close(output_pipe[1]);
  std::string output;
  char buffer[512];
  ssize_t count = 0;
  while (output.size() < 4096 &&
         (count = read(output_pipe[0], buffer, sizeof(buffer))) > 0) {
    output.append(buffer, static_cast<std::size_t>(count));
  }
  close(output_pipe[0]);
  int status = 0;
  pid_t waited = 0;
  do {
    waited = waitpid(child, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    throw std::runtime_error(
        "Hugging Face rejected the token or is unavailable");
  }
  const auto result = nlohmann::json::parse(output, nullptr, false);
  if (!result.is_object() || !result.value("username", std::string{}).size()) {
    throw std::runtime_error("Hugging Face did not return an account name");
  }
  return result.at("username").get<std::string>();
#endif
}

std::optional<std::string> ReadHuggingFaceToken() {
  const auto path = AuthHome() / "token";
  std::error_code error;
  const auto permissions = std::filesystem::status(path, error).permissions();
  if (!error && (permissions & (std::filesystem::perms::group_all |
                                std::filesystem::perms::others_all)) !=
                    std::filesystem::perms::none) {
    throw std::runtime_error(
        "Hugging Face token file permissions are not private");
  }
  std::ifstream input(path);
  if (!input) {
    return std::nullopt;
  }
  std::string token;
  std::getline(input, token);
  return token.empty() ? std::nullopt : std::make_optional(token);
}

std::optional<std::string> ReadHuggingFaceUsername() {
  std::ifstream input(AuthHome() / "naim-auth-status.json");
  if (!input) {
    return std::nullopt;
  }
  const auto status = nlohmann::json::parse(input, nullptr, false);
  if (!status.is_object() || !status.contains("username") ||
      !status.at("username").is_string()) {
    return std::nullopt;
  }
  return status.at("username").get<std::string>();
}

} // namespace naim
