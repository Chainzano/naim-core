#include "naim/host/app/hostd_training_group_support.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "naim/host/app/hostd_command_support.h"

#ifdef __linux__
#include <arpa/inet.h>
#endif

namespace naim::hostd {
namespace {

namespace fs = std::filesystem;
using nlohmann::json;

constexpr int kFirstPort = 39547;
constexpr int kMaxGroupGpus = 1024;
constexpr int kMaxWorkers = 64;
constexpr int kMaxGpusPerWorker = 64;

bool Identifier(const json &value, std::size_t limit = 128) {
  if (!value.is_string())
    return false;
  const auto &text = value.get_ref<const std::string &>();
  return !text.empty() && text.size() <= limit &&
         std::none_of(text.begin(), text.end(),
                      [](unsigned char ch) { return ch <= 32 || ch == 127; });
}

bool PinnedImage(std::string_view image) {
  constexpr std::string_view marker = "@sha256:";
  const auto start = image.find('@');
  if (start == std::string_view::npos || start == 0 || image.front() == '-' ||
      image.substr(start, marker.size()) != marker ||
      image.size() - start - marker.size() != 64 ||
      image.find_first_of(" \t\r\n") != std::string_view::npos)
    return false;
  const auto hex = image.substr(start + marker.size());
  return hex.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

struct Member {
  std::string node;
  int count;
  int offset;
};

struct TrainingGroup {
  std::vector<Member> members;
  std::size_t node_index;
  bool joint;
};

TrainingGroup ReadGroup(const json &job) {
  const auto &raw = job.at("training_group");
  const auto &workers = raw.at("workers");
  const auto &config = job.at("training_config");
  const auto mode = raw.at("mode").get<std::string>();
  if (!Identifier(raw.at("id"), 256) || (mode != "joint" && mode != "independent") ||
      !workers.is_array() || workers.empty() || workers.size() > kMaxWorkers ||
      job.contains("lora_group") || !config.value("lora_peer_node", std::string{}).empty() ||
      config.value("dry_run", false) || config.value("trust_remote_code", false) ||
      config.value("input_preparation", false) || config.value("checkpoint_export", false) ||
      config.value("inspection_only", false) || job.value("method", "") == "dataset_prepare")
    throw std::runtime_error("Invalid training group assignment.");
  const auto &index = raw.at("node_index");
  if (!index.is_number_integer() || index.get<std::uint64_t>() >= workers.size())
    throw std::runtime_error("Training group node index is invalid.");
  TrainingGroup group{{}, index.get<std::size_t>(), mode == "joint"};
  std::set<std::string> unique_members;
  int world = 0;
  for (const auto &worker : workers) {
    const auto &node = worker.at("node_name");
    const auto &devices = worker.at("gpu_ids");
    if (!Identifier(node) || !unique_members.insert(node.get<std::string>()).second ||
        !devices.is_array() || devices.empty() || devices.size() > kMaxGpusPerWorker)
      throw std::runtime_error("Training group workers and GPUs must be explicit.");
    std::set<std::string> unique_devices;
    for (const auto &device : devices) {
      if (!Identifier(device) || !unique_devices.insert(device.get<std::string>()).second)
        throw std::runtime_error("Training group GPU identifiers must be distinct on each node.");
    }
    const auto count = static_cast<int>(devices.size());
    group.members.push_back({node.get<std::string>(), count, world});
    world += count;
  }
  const auto &local = group.members[group.node_index];
  const auto &devices = config.at("gpu_ids");
  // Hostd replaces aliases with the actual local GPU IDs before launch.
  if (world < 2 || world > kMaxGroupGpus || !raw.at("world_size").is_number_integer() ||
      raw.at("world_size") != world || !raw.at("rank_offset").is_number_integer() ||
      raw.at("rank_offset") != local.offset || job.at("node_name") != local.node ||
      !devices.is_array() || devices.size() != static_cast<std::size_t>(local.count) ||
      (group.node_index != 0 && config.contains("storage_publication")))
    throw std::runtime_error("Training group ranks do not match the local assignment.");
  return group;
}

std::string TrustedImage(const json &job) {
  if (!TrainingGroupsEnabled())
    throw std::runtime_error("Configure a digest-pinned local NAIM_TRAINING_IMAGE for groups.");
  if (job.value("runner_profile", "") != "naim-executor")
    return std::getenv("NAIM_TRAINING_IMAGE");
  const auto image =
      job.at("training_config").at("executor_manifest").at("image").get<std::string>();
  const char *allowed = std::getenv("NAIM_TRAINING_GROUP_EXECUTOR_IMAGES");
  if (PinnedImage(image) && allowed) {
    std::istringstream images(allowed);
    for (std::string candidate; images >> candidate;)
      if (candidate == image)
        return image;
  }
  throw std::runtime_error("Add the pinned executor image to the local group image allowlist.");
}

bool SafeProfileName(std::string_view name) {
  constexpr std::string_view chars =
      "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-_.";
  return !name.empty() && name.front() != '.' &&
         name.find_first_not_of(chars) == std::string_view::npos;
}

bool LanAddress(const std::string &text) {
#ifdef __linux__
  in_addr address{};
  if (text.find('\0') != std::string::npos ||
      inet_pton(AF_INET, text.c_str(), &address) != 1)
    return false;
  const auto first = ntohl(address.s_addr) >> 24;
  return first != 0 && first != 127 && first < 224;
#else
  (void)text;
  return false;
#endif
}

struct PeerProfile {
  std::string options;
  std::string host;
};

PeerProfile MountProfile(const HostdCommandSupport &support, const std::string &node) {
  if (!SafeProfileName(node))
    throw std::runtime_error("Invalid training group profile name.");
  const auto profile = fs::path(std::getenv("NAIM_LORA_PROFILES")) / node;
  const auto path = profile.string();
  if (path.find(':') != std::string::npos ||
      std::any_of(path.begin(), path.end(), [](unsigned char ch) { return ch < 32 || ch == 127; }))
    throw std::runtime_error("Training group profile has an invalid bind mount path.");
  if (!fs::is_directory(fs::symlink_status(profile)))
    throw std::runtime_error("Missing or insecure training group peer profile.");

  PeerProfile result;
  for (const std::string name : {"identity.pem", "key.pem", "peer.pem", "endpoint.json"}) {
    const auto file = profile / name;
    const auto status = fs::symlink_status(file);
    if (!fs::is_regular_file(status) ||
        (name == "key.pem" && (status.permissions() &
         (fs::perms::group_all | fs::perms::others_all)) != fs::perms::none))
      throw std::runtime_error("Missing or insecure training group profile file: " + name);
    result.options += " -v " +
        support.ShellQuote(file.string() + ":/run/naim/group/" + node + "/" + name + ":ro");
  }
  const auto endpoint_path = profile / "endpoint.json";
  if (fs::file_size(endpoint_path) > 4096)
    throw std::runtime_error("Training group endpoint profile is too large.");
  std::ifstream input(endpoint_path);
  const auto endpoint = json::parse(input);
  result.host = endpoint.at("host").get<std::string>();
  if (!LanAddress(result.host))
    throw std::runtime_error("Configure a unicast IPv4 address for the primary training host.");
  return result;
}

}  // namespace

bool TrainingGroupsEnabled() {
#ifdef __linux__
  const char *image = std::getenv("NAIM_TRAINING_IMAGE");
  return image && PinnedImage(image);
#else
  return false;
#endif
}

bool TrainingGroupsTlsEnabled() {
  const char *profiles = std::getenv("NAIM_LORA_PROFILES");
  std::error_code error;
  return TrainingGroupsEnabled() && profiles && fs::path(profiles).is_absolute() &&
         fs::is_directory(fs::symlink_status(profiles, error));
}

std::string ResolveTrainingGroupImage(const json &job) {
  const auto group = ReadGroup(job);
  if (group.joint && group.members.size() > 1 && !TrainingGroupsTlsEnabled())
    throw std::runtime_error("Configure local NAIM_LORA_PROFILES for joint training over the LAN.");
  return TrustedImage(job);
}

std::string TrainingGroupDockerOptions(const HostdCommandSupport &support,
                                       const json &job, const std::string &image) {
  const auto group = ReadGroup(job);
  if (image != TrustedImage(job))
    throw std::runtime_error("The image must match the trusted local training group image.");
  if (!group.joint || group.members.size() == 1)
    return " --pull=never --network none";
  if (!TrainingGroupsTlsEnabled())
    throw std::runtime_error("Configure local NAIM_LORA_PROFILES for joint training over the LAN.");
  std::string options = " --pull=never";
  if (group.node_index != 0)
    return options + MountProfile(support, group.members.front().node).options;

  std::string address;
  for (std::size_t index = 1; index < group.members.size(); ++index) {
    const auto &peer = group.members[index];
    const auto profile = MountProfile(support, peer.node);
    if (!address.empty() && address != profile.host)
      throw std::runtime_error("All training group profiles must use the same primary IPv4 address.");
    address = profile.host;
    options += profile.options;
    for (auto rank = peer.offset; rank < peer.offset + peer.count; ++rank) {
      const auto port = std::to_string(kFirstPort + rank - 1);
      options += " --publish " +
                 support.ShellQuote(address + ":" + port + ":" + port + "/tcp");
    }
  }
  return options;
}

}  // namespace naim::hostd
