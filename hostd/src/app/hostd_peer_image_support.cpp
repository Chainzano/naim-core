#include "naim/host/app/hostd_peer_image_support.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

#include "naim/host/app/hostd_image_archive_filter.h"
#include "naim/runtime/peer_image_policy.h"

namespace naim::hostd {
namespace {

constexpr std::size_t kStreamBlockBytes = 1024U * 1024U;

// The operator supplies these values outside the peer protocol. An empty
// result means the normal transfer policy applies to this exact tag.
std::string ImagePin(const char* setting, const std::string& image) {
  const char* configured = std::getenv(setting);
  if (!configured) return {};
  using Json = nlohmann::json;
  std::set<std::string> keys;
  const auto unique_keys = [&](int depth, Json::parse_event_t event, Json& value) {
    if (depth > 1 || (event == Json::parse_event_t::key &&
                      !keys.insert(value.get<std::string>()).second)) {
      throw std::runtime_error("Invalid or duplicate image pin.");
    }
    return true;
  };
  const auto pins = Json::parse(configured, unique_keys, false);
  if (!pins.is_object()) throw std::runtime_error(std::string("Invalid ") + setting);
  for (const auto& [tag, value] : pins.items()) {
    if (!naim::PeerImagePolicy::IsTransferable(tag) || !value.is_string()) {
      throw std::runtime_error("Expected a release image tag and an image pin.");
    }
    const auto& pin = value.get_ref<const std::string&>();
    if (pin.size() != 71 || !pin.starts_with("sha256:") ||
        pin.find_first_not_of("0123456789abcdef", 7) != std::string::npos) {
      throw std::runtime_error("Invalid image pin for " + tag);
    }
  }
  return pins.value(image, std::string{});
}

}  // namespace

HostdPeerImageSupport::HostdPeerImageSupport(const HostdCommandSupport& command_support)
    : command_support_(command_support) {}

bool HostdPeerImageSupport::LoadFromPeers(
    const std::string& image,
    const Source& source,
    const std::chrono::seconds wait) const {
  if (source.backend == nullptr || source.node_name.empty() ||
      !naim::PeerImagePolicy::IsTransferable(image)) {
    return false;
  }
  const auto pins = ExpectedPins(image);
  const auto deadline = std::chrono::steady_clock::now() + wait;
  bool waiting_reported = false;
  while (true) {
    for (const auto& peer : PeersWithImage(ReadPeerState(source.state_root), image)) {
      if (peer.name != source.node_name && LoadFromPeer(image, source, peer, pins)) {
        return true;
      }
    }
    if (std::chrono::steady_clock::now() + kRetryInterval > deadline) {
      return false;
    }
    if (!waiting_reported) {
      std::cout << "peer_image_wait image=" << image << " seconds=" << wait.count() << "\n";
      waiting_reported = true;
    }
    std::this_thread::sleep_for(kRetryInterval);
  }
}

std::vector<HostdPeerImageSupport::Candidate> HostdPeerImageSupport::PeersWithImage(
    const nlohmann::json& peer_state, const std::string& image) {
  std::vector<std::tuple<int, std::string, std::string>> peers;
  if (!peer_state.is_object() || !peer_state.contains("peers") ||
      !peer_state.at("peers").is_array()) {
    return {};
  }
  for (const auto& peer : peer_state.at("peers")) {
    if (!peer.is_object() || !peer.contains("tcp_reachable") || peer.at("tcp_reachable") != true ||
        !peer.contains("peer_node_name") || !peer.at("peer_node_name").is_string() ||
        !peer.contains("peer_endpoint") || !peer.at("peer_endpoint").is_string() ||
        !peer.contains("images") || !peer.at("images").is_array()) {
      continue;
    }
    const auto& images = peer.at("images");
    const bool has_image = std::any_of(images.begin(), images.end(), [&](const auto& value) {
      return value == image;
    });
    const auto& name = peer.at("peer_node_name").get_ref<const std::string&>();
    const auto& endpoint = peer.at("peer_endpoint").get_ref<const std::string&>();
    if (has_image && !name.empty() && naim::PeerImagePolicy::IsDirectEndpoint(endpoint)) {
      // A peer without a measured round trip goes last.
      const auto rtt = peer.find("rtt_ms");
      peers.emplace_back(
          rtt != peer.end() && rtt->is_number_integer() && rtt->get<int>() > 0
              ? rtt->get<int>()
              : std::numeric_limits<int>::max(),
          name, endpoint);
    }
  }
  std::sort(peers.begin(), peers.end());
  std::vector<Candidate> candidates;
  candidates.reserve(peers.size());
  for (auto& [_, name, endpoint] : peers) {
    candidates.push_back({std::move(name), std::move(endpoint)});
  }
  return candidates;
}

nlohmann::json HostdPeerImageSupport::ReadPeerState(
    const std::filesystem::path& state_root) const {
  std::ifstream input(state_root / "peer-discovery.json");
  if (!input.is_open()) {
    return nlohmann::json::object();
  }
  const std::string text{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  const auto parsed = nlohmann::json::parse(text, nullptr, false);
  return parsed.is_discarded() ? nlohmann::json::object() : parsed;
}

HostdPeerImageSupport::ImagePins HostdPeerImageSupport::ExpectedPins(const std::string& image) {
  if (!naim::PeerImagePolicy::IsTransferable(image)) return {};
  return {ImagePin("NAIM_HOSTD_IMAGE_LAYER_PINS", image),
          ImagePin("NAIM_HOSTD_IMAGE_RUNTIME_PINS", image)};
}

std::optional<HostdPeerImageSupport::ImagePins> HostdPeerImageSupport::Inspect(
    const std::string& image, const bool runtime) const {
  std::string format(naim::PeerImagePolicy::kContentInspectFormat);
  if (runtime) format += "\n{{json .Config}}";
  int status = 0;
  const std::string output = command_support_.RunCommandCapture(
      command_support_.ResolvedDockerCommand() + " image inspect --format " +
          command_support_.ShellQuote(format) + " " + command_support_.ShellQuote(image) +
          " 2>/dev/null",
      &status);
  if (status != 0) return std::nullopt;
  const std::string_view text(output);
  const auto separator = text.find('\n');
  ImagePins result;
  result.layers = naim::PeerImagePolicy::ContentId(text.substr(0, separator));
  if (runtime && separator != std::string_view::npos) {
    result.runtime = naim::PeerImagePolicy::RuntimeId(result.layers, text.substr(separator + 1));
  }
  return result;
}

bool HostdPeerImageSupport::LocalImageAvailable(const std::string& image) const {
  const auto pins = ExpectedPins(image);
  if (pins.layers.empty() && pins.runtime.empty()) {
    return command_support_.RunCommandOk(
        command_support_.ResolvedDockerCommand() + " image inspect " +
        command_support_.ShellQuote(image) + " >/dev/null 2>&1");
  }
  const auto actual = Inspect(image, !pins.runtime.empty());
  if (!actual) return false;
  if (!pins.Matches(*actual)) {
    throw std::runtime_error("Local image differs from the operator pins: " + image);
  }
  return true;
}

bool HostdPeerImageSupport::LoadFromPeer(
    const std::string& image,
    const Source& source,
    const Candidate& peer,
    const ImagePins& pins) const {
  const auto& peer_node_name = peer.name;
#if defined(_WIN32)
  (void)image;
  (void)source;
  (void)peer_node_name;
  (void)pins;
  return false;
#else
  nlohmann::json ticket;
  try {
    ticket = source.backend->RequestImageTransferTicket(source.node_name, peer_node_name, image);
  } catch (const std::exception& error) {
    std::cerr << "peer_image_ticket_failed image=" << image << " source=" << peer_node_name
              << " error=" << error.what() << "\n";
    return false;
  }
  const auto text = [&ticket](const char* key) {
    const auto found = ticket.is_object() ? ticket.find(key) : ticket.end();
    return ticket.is_object() && found != ticket.end() && found->is_string()
               ? found->get<std::string>()
               : std::string{};
  };
  const std::string endpoint = text("source_endpoint");
  const std::string ticket_id = text("ticket_id");
  // The discovery snapshot and the controller must select the same route.
  // A stale ticket can be skipped without stopping the other candidates.
  if (text("status") != "issued" || ticket_id.empty() || endpoint != peer.endpoint ||
      text("requester_node_name") != source.node_name || text("source_node_name") != peer.name ||
      text("image") != image) {
    std::cerr << "peer_image_ticket_refused image=" << image << " source=" << peer_node_name
              << " status=" << text("status") << "\n";
    return false;
  }

  // The ticket goes in a private file, not on a command line.
  std::string directory_template =
      (std::filesystem::temp_directory_path() / "naim-peer-image-XXXXXX").string();
  if (mkdtemp(directory_template.data()) == nullptr) {
    return false;
  }
  const std::filesystem::path directory(directory_template);
  const auto started = std::chrono::steady_clock::now();
  std::string expected_content;
  std::string failure;
  try {
    const auto request_path = directory / "request.json";
    const auto headers_path = directory / "headers.txt";
    {
      std::ofstream request(request_path, std::ios::trunc);
      request << nlohmann::json{{"ticket_id", ticket_id}, {"image", image}}.dump();
    }
    const char* curl_override = std::getenv("NAIM_CURL_PATH");
    const std::string curl = curl_override != nullptr && *curl_override != '\0'
                                 ? std::string(curl_override)
                                 : std::string("curl");
    const std::string curl_command =
        command_support_.ShellQuote(curl) +
        // A source that sends less than 64 KiB/s for 2 minutes has stopped.
        " -q --noproxy '*' -fsS --connect-timeout 10 --speed-limit 65536 --speed-time 120 -D " +
        command_support_.ShellQuote(headers_path.string()) +
        " -H 'Content-Type: application/json' --data-binary @" +
        command_support_.ShellQuote(request_path.string()) + " " +
        command_support_.ShellQuote(endpoint + "/peer/v1/images/export") + " 2>/dev/null";
    failure = StreamIntoDockerLoad(curl_command, image);
    std::ifstream headers(headers_path);
    for (std::string line; std::getline(headers, line);) {
      std::string lower = line;
      std::transform(lower.begin(), lower.end(), lower.begin(),
                     [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
      if (lower.starts_with("x-naim-image-content:")) {
        expected_content = command_support_.Trim(line.substr(line.find(':') + 1));
      }
    }
  } catch (const std::exception& error) {
    failure = error.what();
  }
  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);

  // Only the layer ID comes from the source. Runtime settings stay local.
  const auto actual = failure.empty() ? Inspect(image, !pins.runtime.empty()) : std::nullopt;
  const auto loaded_content = actual ? actual->layers : std::string{};
  const bool wrong_pin = actual && !pins.Matches(*actual);
  if (failure.empty() &&
      (wrong_pin || expected_content.empty() || loaded_content != expected_content)) {
    failure = wrong_pin ? "content differs from the operator pin" : "content differs from the source";
    if (actual) {
      command_support_.RunCommandOk(command_support_.ResolvedDockerCommand() + " image rm " +
                                    command_support_.ShellQuote(image) + " >/dev/null 2>&1");
    }
  }
  if (!failure.empty()) {
    std::cerr << "peer_image_load_failed image=" << image << " source=" << peer_node_name
              << " reason=" << failure << " expected_content=" << expected_content
              << " loaded_content=" << loaded_content << "\n";
    return false;
  }
  const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::steady_clock::now() - started)
                           .count();
  std::cout << "peer_image_loaded image=" << image << " source=" << peer_node_name
            << " seconds=" << seconds << "\n";
  return true;
#endif
}

std::string HostdPeerImageSupport::StreamIntoDockerLoad(
    const std::string& curl_command, const std::string& image) const {
#if defined(_WIN32)
  (void)curl_command;
  (void)image;
  return "not supported";
#else
  // `docker load` reads from a socket: a send to a stopped `docker load`
  // gives EPIPE (MSG_NOSIGNAL), not SIGPIPE in Hostd.
  int sockets[2] = {-1, -1};
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) {
    return "socketpair failed";
  }
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO);
  posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
  std::string shell = "/bin/sh";
  std::string flag = "-c";
  std::string load_command = command_support_.ResolvedDockerCommand() + " load -q";
  char* arguments[] = {shell.data(), flag.data(), load_command.data(), nullptr};
  pid_t load_pid = -1;
  const int spawned =
      posix_spawn(&load_pid, shell.c_str(), &actions, nullptr, arguments, environ);
  posix_spawn_file_actions_destroy(&actions);
  close(sockets[1]);
  if (spawned != 0) {
    close(sockets[0]);
    return "docker load did not start";
  }

  std::string failure;
  FILE* download = popen(curl_command.c_str(), "r");
  if (download == nullptr) {
    failure = "curl did not start";
  } else {
    HostdImageArchiveFilter filter(image);
    std::string block(kStreamBlockBytes, '\0');
    std::string forward;
    std::size_t count = 0;
    while (failure.empty() && (count = fread(block.data(), 1, block.size(), download)) > 0) {
      forward.clear();
      if (!filter.Feed(std::string_view(block.data(), count), &forward)) {
        failure = "archive refused: " + filter.error();
        break;
      }
      std::size_t offset = 0;
      while (offset < forward.size()) {
        const ssize_t sent =
            send(sockets[0], forward.data() + offset, forward.size() - offset, MSG_NOSIGNAL);
        if (sent <= 0) {
          failure = "docker load stopped";
          break;
        }
        offset += static_cast<std::size_t>(sent);
      }
    }
    if (failure.empty() && !filter.Complete()) {
      failure = "archive is cut";
    }
    // After a refusal `docker load` gets a cut archive and applies no name.
    close(sockets[0]);
    sockets[0] = -1;
    const int download_status = pclose(download);
    if (failure.empty() &&
        (download_status == -1 || !WIFEXITED(download_status) || WEXITSTATUS(download_status) != 0)) {
      failure = "download failed";
    }
  }
  if (sockets[0] >= 0) close(sockets[0]);
  int load_status = 0;
  while (waitpid(load_pid, &load_status, 0) < 0 && errno == EINTR) {
  }
  if (failure.empty() && (!WIFEXITED(load_status) || WEXITSTATUS(load_status) != 0)) {
    failure = "docker load failed";
  }
  return failure;
#endif
}

}  // namespace naim::hostd
