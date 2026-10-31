#include "naim/execution/workspace_owner.h"
#include "naim/execution/workspace_file_protocol.h"
#include "naim/execution/workspace_task_router.h"
#include <map>
#include <mutex>
#include <stdexcept>

namespace naim::execution {
namespace {
constexpr char channel[] = "naim-workspace-owner-v1";
bool within(const std::filesystem::path &path,
            const std::filesystem::path &root) {
  const auto relative = path.lexically_relative(root);
  if (relative.empty() || relative.is_absolute())
    return false;
  for (const auto &part : relative)
    if (part == "..")
      return false;
  return true;
}
void absolute_path(const std::filesystem::path &path) {
  if (!path.is_absolute() || path != path.lexically_normal() ||
      path.native().find('\0') != std::string::npos)
    throw std::invalid_argument(
        "Workspace owner paths must be absolute and normalized");
}
void principal_name(const std::string &principal) {
  if (principal.empty() || principal.size() > 4096 ||
      principal.find('\0') != std::string::npos)
    throw std::invalid_argument("A verified workspace principal is required");
}
} // namespace

struct WorkspaceOwnerServer::Impl {
  WorkspaceOwnerConfig config;
  std::mutex mutex;
  std::map<std::string, std::shared_ptr<WorkspaceTaskRouter>> owners;
  // Destroy the transport first. It joins admitted calls before owners stop.
  std::unique_ptr<LocalHandsServer> server;

  explicit Impl(WorkspaceOwnerConfig settings) : config(std::move(settings)) {
    if (!config.source_owners || config.source_owners > 4096 ||
        config.sources.empty())
      throw std::invalid_argument(
          "Configure the workspace sources and owner resource limit");
    for (const auto &path :
         {config.tasks.private_state, config.tasks.runtime_root,
          config.tasks.bindings_directory}) {
      absolute_path(path);
      config.source_policy.protected_paths.push_back(path);
    }
    for (const auto &mapping : config.sources) {
      absolute_path(mapping.head_root);
      absolute_path(mapping.owner_root);
      if (!std::filesystem::is_directory(mapping.owner_root) ||
          std::filesystem::canonical(mapping.owner_root) != mapping.owner_root)
        throw std::invalid_argument(
            "The configured workspace source must be a real directory");
      for (const auto &other : config.sources)
        if (&mapping != &other && (within(mapping.head_root, other.head_root) ||
                                   within(other.head_root, mapping.head_root)))
          throw std::invalid_argument(
              "Workspace source mappings must not overlap");
    }
    for (const auto &path : config.source_policy.protected_paths)
      absolute_path(path);
    LocalHandsLimits limits;
    // One outer request and one nested retained-process response. Keep the
    // SDK's existing 1 MiB operation payload; allow bounded envelope overhead.
    limits.frame_bytes = 2 * 1024 * 1024;
    limits.frame_timeout = std::chrono::seconds(35);
    server = std::make_unique<LocalHandsServer>(
        config.endpoint, config.head_uid, channel,
        [this](const auto &operation, const auto &request) {
          return Call(operation, request);
        },
        limits);
  }
  Json Call(const std::string &operation, const Json &request) {
    if (!request.is_object() || request.size() != 6)
      throw std::invalid_argument("Invalid workspace owner envelope");
    const auto principal = request.at("principal").get<std::string>();
    principal_name(principal);
    const std::filesystem::path head_source =
        request.at("sourceRoot").get<std::string>();
    absolute_path(head_source);
    std::filesystem::path source;
    for (const auto &mapping : config.sources)
      if (within(head_source, mapping.head_root)) {
        source = head_source == mapping.head_root
                     ? mapping.owner_root
                     : (mapping.owner_root /
                        head_source.lexically_relative(mapping.head_root))
                           .lexically_normal();
        break;
      }
    if (source.empty() || std::filesystem::weakly_canonical(source) != source)
      throw std::runtime_error(
          "The source is outside the configured workspace mapping");
    for (const auto &path : config.source_policy.protected_paths)
      if (within(source, path))
        throw std::runtime_error(
            "Private owner state cannot be used as a project source");
    const auto timeout_ms = request.at("timeoutMs").get<std::int64_t>();
    if (timeout_ms <= 0 || timeout_ms > 30000)
      throw std::invalid_argument(
          "The owner observation timeout must be from 1 to 30000 ms");
    const auto key = workspace_file_content_sha256(
        Json::array({principal, source.string()}).dump());
    std::shared_ptr<WorkspaceTaskRouter> owner;
    {
      std::lock_guard lock(mutex);
      const auto found = owners.find(key);
      if (found != owners.end())
        owner = found->second;
      else {
        if (owners.size() >= config.source_owners)
          return {{"status", "unavailable"},
                  {"code", "source_owner_limit"},
                  {"policy", {{"sourceOwners", config.source_owners}}},
                  {"message",
                   "The configured source owner limit has been reached"}};
        auto tasks = config.tasks;
        tasks.principal = principal;
        // Operation IDs are scoped to the principal and source, including
        // cancellation before creation. Other sources cannot observe them.
        tasks.private_state /= key;
        owner = std::make_shared<WorkspaceTaskRouter>(std::move(tasks), source,
                                                      config.source_policy);
        owners.emplace(key, owner);
      }
    }
    return owner->Call(operation, request.at("argument"),
                       request.at("bindingId").get<std::string>(),
                       request.at("approved").get<bool>(),
                       std::chrono::milliseconds(timeout_ms));
  }
};

WorkspaceOwnerServer::WorkspaceOwnerServer(WorkspaceOwnerConfig config)
    : impl_(std::make_unique<Impl>(std::move(config))) {}
WorkspaceOwnerServer::~WorkspaceOwnerServer() = default;

WorkspaceOwnerClient::WorkspaceOwnerClient(std::filesystem::path endpoint,
                                           std::uint64_t owner_uid)
    : client_(std::move(endpoint), owner_uid, channel, 2 * 1024 * 1024) {}

Json WorkspaceOwnerClient::Call(const std::string &principal,
                                const std::filesystem::path &source,
                                const std::string &operation,
                                const Json &argument,
                                const std::string &binding, bool approved,
                                std::chrono::milliseconds timeout,
                                std::stop_token stop) const {
  principal_name(principal);
  absolute_path(source);
  if (timeout <= std::chrono::milliseconds::zero() ||
      timeout > std::chrono::seconds(30))
    throw std::invalid_argument(
        "The owner observation timeout must be from 1 to 30000 ms");
  // One attempt. A disconnect cancels observation, never an unknown effect.
  return client_.Call(operation,
                      {{"principal", principal},
                       {"sourceRoot", source.string()},
                       {"argument", argument},
                       {"bindingId", binding},
                       {"approved", approved},
                       {"timeoutMs", timeout.count()}},
                      timeout, stop);
}
} // namespace naim::execution
