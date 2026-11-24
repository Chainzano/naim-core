#include "naim/execution/workspace_owner.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/workspace_file_protocol.h"
#include "naim/execution/workspace_import.h"
#include "naim/execution/workspace_task_router.h"
#include <chrono>
#include <map>
#include <mutex>
#include <stdexcept>
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::execution {
namespace {
constexpr char channel[] = "naim-workspace-owner-v1";
bool within(const std::filesystem::path &path,
            const std::filesystem::path &root) {
#if defined(_WIN32)
  return detail::windows::path_within(path, root);
#else
  const auto relative = path.lexically_relative(root);
  if (relative.empty() || relative.is_absolute())
    return false;
  for (const auto &part : relative)
    if (part == "..")
      return false;
  return true;
#endif
}
void absolute_path(const std::filesystem::path &path) {
  if (!path.is_absolute() || path != path.lexically_normal() ||
      path.native().find(std::filesystem::path::value_type{}) !=
          std::string::npos)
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
  std::map<std::string, std::shared_ptr<WorkspaceImports>> import_owners;
  // Activity for the idle exit: running calls, the end of the last call and
  // the Head processes that called this owner.
  mutable std::mutex activity_mutex;
  std::size_t running_calls = 0;
  std::chrono::steady_clock::time_point last_call =
      std::chrono::steady_clock::now();
#if defined(_WIN32)
  mutable std::map<DWORD, detail::windows::Handle> heads;
#endif
  // Destroy the transport first. It joins admitted calls before owners stop.
  std::unique_ptr<LocalHandsServer> server;

  struct ActiveCall {
    Impl &owner;
    explicit ActiveCall(Impl &impl) : owner(impl) {
      const std::lock_guard lock(owner.activity_mutex);
      ++owner.running_calls;
    }
    ~ActiveCall() {
      const std::lock_guard lock(owner.activity_mutex);
      --owner.running_calls;
      owner.last_call = std::chrono::steady_clock::now();
    }
    ActiveCall(const ActiveCall &) = delete;
    ActiveCall &operator=(const ActiveCall &) = delete;
  };
  void ObserveHead([[maybe_unused]] std::uint32_t process_id) {
#if defined(_WIN32)
    const std::lock_guard lock(activity_mutex);
    if (heads.contains(process_id))
      return;
    detail::windows::Handle process(
        OpenProcess(SYNCHRONIZE, FALSE, process_id));
    if (process)
      heads.emplace(process_id, std::move(process));
#endif
  }
  bool Idle(std::chrono::milliseconds grace) const {
    const std::lock_guard lock(activity_mutex);
#if defined(_WIN32)
    std::erase_if(heads, [](const auto &head) {
      return WaitForSingleObject(head.second.get(), 0) == WAIT_OBJECT_0;
    });
    if (!heads.empty())
      return false;
#endif
    return running_calls == 0 &&
           std::chrono::steady_clock::now() - last_call >= grace;
  }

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
    for (const auto &mapping : config.sources)
      config.source_policy.protected_paths.push_back(mapping.owner_root /
                                                     ".maglev-device-imports");
    for (const auto &path : config.source_policy.protected_paths)
      absolute_path(path);
    LocalHandsLimits limits;
    // One outer request and one nested retained-process response. Keep the
    // SDK's existing 1 MiB operation payload; allow bounded envelope overhead.
    limits.frame_bytes = 2 * 1024 * 1024;
    limits.frame_timeout = std::chrono::seconds(35);
    limits.client_process = [this](std::uint32_t process_id) {
      ObserveHead(process_id);
    };
    server = std::make_unique<LocalHandsServer>(
        config.endpoint,
#if defined(_WIN32)
        config.head_sid.empty() ? detail::windows::current_user_sid()
                                : config.head_sid,
#else
        config.head_uid,
#endif
        channel,
        [this](const auto &operation, const auto &request) {
          return Call(operation, request);
        },
        limits);
  }
  Json Call(const std::string &operation, const Json &request) {
    const ActiveCall active(*this);
    if (operation == "owner_health") {
      if (!request.empty())
        throw std::invalid_argument("Owner health has no request fields");
      return {{"status", "ok"},
              {"role", "workspace-owner"},
              {"protocol", channel},
#if defined(_WIN32)
              {"processId", GetCurrentProcessId()}
#else
              {"processId", ::getpid()}
#endif
      };
    }
    if (!request.is_object() || request.size() != 6)
      throw std::invalid_argument("Invalid workspace owner envelope");
    const auto principal = request.at("principal").get<std::string>();
    principal_name(principal);
    const std::filesystem::path head_source =
        detail::path_from_bytes(request.at("sourceRoot").get<std::string>());
    absolute_path(head_source);
    std::filesystem::path source;
    const WorkspaceSourceMapping *selected_mapping = nullptr;
    for (const auto &mapping : config.sources)
      if (within(head_source, mapping.head_root)) {
        selected_mapping = &mapping;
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
    auto source_policy = config.source_policy;
    const auto import_base =
        selected_mapping->owner_root / ".maglev-device-imports";
    if (is_workspace_import_operation(operation) ||
        within(source, import_base)) {
      const auto import_key = workspace_file_content_sha256(
          Json::array(
              {principal, detail::path_bytes(selected_mapping->owner_root)})
              .dump());
      std::shared_ptr<WorkspaceImports> importer;
      {
        const std::lock_guard lock(mutex);
        auto &selected = import_owners[import_key];
        if (!selected) {
          const auto parent =
              config.tasks.private_state / "device-source-imports";
          for (const auto &directory :
               {config.tasks.private_state, parent, parent / import_key}) {
#if defined(_WIN32)
            detail::windows::private_directory(directory);
#else
            if (!std::filesystem::exists(directory) &&
                ::mkdir(directory.c_str(), 0700) != 0)
              throw std::runtime_error(
                  "Cannot create private source import state");
            struct stat metadata{};
            if (::lstat(directory.c_str(), &metadata) != 0 ||
                !S_ISDIR(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
                (metadata.st_mode & 0077) != 0 ||
                std::filesystem::canonical(directory) != directory)
              throw std::runtime_error(
                  "Source imports need private real state directories");
#endif
          }
          selected = std::make_shared<WorkspaceImports>(
              parent / import_key, selected_mapping->owner_root,
              selected_mapping->head_root, principal,
              config.source_import_limits, config.retained_source_imports);
        }
        importer = selected;
      }
      if (is_workspace_import_operation(operation)) {
        if (head_source != selected_mapping->head_root ||
            !request.at("bindingId").get<std::string>().empty())
          throw std::invalid_argument(
              "Import transport must select its configured mapping root");
        return importer->Call(operation, request.at("argument"),
                              request.at("approved").get<bool>());
      }
      if (!importer->IsCommittedSource(source))
        throw std::invalid_argument(
            "Only this principal's committed import may be a project source");
      std::erase(source_policy.protected_paths, import_base);
    }
    for (const auto &path : source_policy.protected_paths)
      if (within(source, path))
        throw std::runtime_error(
            "Private owner state cannot be used as a project source");
    const auto timeout_ms = request.at("timeoutMs").get<std::int64_t>();
    if (timeout_ms <= 0 || timeout_ms > 30000)
      throw std::invalid_argument(
          "The owner observation timeout must be from 1 to 30000 ms");
    const auto key = workspace_file_content_sha256(
        Json::array({principal, detail::path_bytes(source)}).dump());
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
                                                      source_policy);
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
bool WorkspaceOwnerServer::Idle(std::chrono::milliseconds grace) const {
  return impl_->Idle(grace);
}

WorkspaceOwnerClient::WorkspaceOwnerClient(std::filesystem::path endpoint,
                                           std::uint64_t owner_uid)
    : client_(std::move(endpoint), owner_uid, channel, 2 * 1024 * 1024) {}
#if defined(_WIN32)
WorkspaceOwnerClient::WorkspaceOwnerClient(std::filesystem::path endpoint,
                                           std::string owner_sid)
    : client_(std::move(endpoint), std::move(owner_sid), channel,
              2 * 1024 * 1024) {}
#endif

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
                       {"sourceRoot", detail::path_bytes(source)},
                       {"argument", argument},
                       {"bindingId", binding},
                       {"approved", approved},
                       {"timeoutMs", timeout.count()}},
                      timeout, stop);
}
} // namespace naim::execution
