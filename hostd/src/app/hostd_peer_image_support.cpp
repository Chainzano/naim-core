#include "app/hostd_peer_image_support.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "naim/runtime/peer_image_policy.h"

namespace naim::hostd {

HostdPeerImageSupport::HostdPeerImageSupport(const HostdCommandSupport& command_support)
    : command_support_(command_support) {}

bool HostdPeerImageSupport::LoadFromPeers(
    const std::string& image,
    const Source& source,
    const std::chrono::seconds wait) const {
  if (source.backend == nullptr || !naim::PeerImagePolicy::IsTransferable(image)) {
    return false;
  }
  const auto deadline = std::chrono::steady_clock::now() + wait;
  bool waiting_reported = false;
  while (true) {
    for (const auto& peer : PeersWithImage(ReadPeerState(source.state_root), image)) {
      if (LoadFromPeer(image, source, peer)) {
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

std::vector<std::string> HostdPeerImageSupport::PeersWithImage(
    const nlohmann::json& peer_state, const std::string& image) {
  std::vector<std::pair<int, std::string>> peers;
  if (!peer_state.is_object() || !peer_state.contains("peers") ||
      !peer_state.at("peers").is_array()) {
    return {};
  }
  for (const auto& peer : peer_state.at("peers")) {
    if (!peer.is_object() || !peer.value("tcp_reachable", false) ||
        !peer.contains("images") || !peer.at("images").is_array()) {
      continue;
    }
    const auto& images = peer.at("images");
    const bool has_image = std::any_of(images.begin(), images.end(), [&](const auto& value) {
      return value.is_string() && value.template get<std::string>() == image;
    });
    const std::string name = peer.value("peer_node_name", std::string{});
    if (has_image && !name.empty()) {
      peers.emplace_back(peer.value("rtt_ms", 0), name);
    }
  }
  std::sort(peers.begin(), peers.end());
  std::vector<std::string> names;
  names.reserve(peers.size());
  for (auto& [_, name] : peers) names.push_back(std::move(name));
  return names;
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

std::string HostdPeerImageSupport::LocalContentId(const std::string& image) const {
  int status = 0;
  const std::string output = command_support_.RunCommandCapture(
      command_support_.ResolvedDockerCommand() + " image inspect --format " +
          command_support_.ShellQuote(std::string(naim::PeerImagePolicy::kContentInspectFormat)) +
          " " + command_support_.ShellQuote(image) + " 2>/dev/null",
      &status);
  return status == 0 ? naim::PeerImagePolicy::ContentId(output) : std::string{};
}

bool HostdPeerImageSupport::LoadFromPeer(
    const std::string& image,
    const Source& source,
    const std::string& peer_node_name) const {
#if defined(_WIN32)
  (void)image;
  (void)source;
  (void)peer_node_name;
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
  const std::string endpoint = ticket.value("source_endpoint", std::string{});
  const std::string ticket_id = ticket.value("ticket_id", std::string{});
  if (ticket.value("status", std::string{}) != "issued" || endpoint.empty() ||
      ticket_id.empty()) {
    std::cerr << "peer_image_ticket_refused image=" << image << " source=" << peer_node_name
              << " status=" << ticket.value("status", std::string{}) << "\n";
    return false;
  }

  // The ticket goes in a private file, not on a command line.
  std::string directory_template =
      (std::filesystem::temp_directory_path() / "naim-peer-image-XXXXXX").string();
  if (mkdtemp(directory_template.data()) == nullptr) {
    return false;
  }
  const std::filesystem::path directory(directory_template);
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
  // `docker load` fails on a cut stream; the content check below catches
  // any other difference.
  const std::string command =
      command_support_.ShellQuote(curl) +
      // A source that sends less than 64 KiB/s for 2 minutes has stopped.
      " -fsS --connect-timeout 10 --speed-limit 65536 --speed-time 120 -D " +
      command_support_.ShellQuote(headers_path.string()) +
      " -H 'Content-Type: application/json' --data-binary @" +
      command_support_.ShellQuote(request_path.string()) + " " +
      command_support_.ShellQuote(endpoint + "/peer/v1/images/export") + " | " +
      command_support_.ResolvedDockerCommand() + " load -q >/dev/null";
  const auto started = std::chrono::steady_clock::now();
  command_support_.RunCommandOk(command);

  std::string expected_content;
  std::ifstream headers(headers_path);
  for (std::string line; std::getline(headers, line);) {
    std::string lower = line;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (lower.starts_with("x-naim-image-content:")) {
      expected_content = command_support_.Trim(line.substr(line.find(':') + 1));
    }
  }
  headers.close();
  std::error_code ignored;
  std::filesystem::remove_all(directory, ignored);

  const std::string loaded_content = LocalContentId(image);
  if (expected_content.empty() || loaded_content != expected_content) {
    if (!loaded_content.empty()) {
      // A tag with other content than the source has must not stay.
      command_support_.RunCommandOk(command_support_.ResolvedDockerCommand() + " image rm " +
                                    command_support_.ShellQuote(image) + " >/dev/null 2>&1");
    }
    std::cerr << "peer_image_load_failed image=" << image << " source=" << peer_node_name
              << " expected_content=" << expected_content << " loaded_content=" << loaded_content << "\n";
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

}  // namespace naim::hostd
