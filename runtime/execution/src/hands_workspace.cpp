#include "naim/execution/hands_workspace.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/task_file_descriptor.h"
#include "naim/execution/task_files.h"
#include "naim/execution/workspace_file_protocol.h"
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#else
#include <fcntl.h>
#include <stdexcept>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::execution {
namespace {
std::filesystem::path checked_root(const std::filesystem::path &root) {
  if (root.native().find(std::filesystem::path::value_type{}) !=
      std::string::npos)
    throw std::invalid_argument("A source path cannot contain a null byte");
  return std::filesystem::weakly_canonical(root);
}
std::string source_identity(const std::string &principal,
                            const std::filesystem::path &root) {
#if defined(_WIN32)
  const auto identity = Json::array(
      {principal, detail::path_bytes(root), TaskFile::RootIdentity(root)});
#elif defined(__linux__)
  struct statx metadata{};
  if (::statx(AT_FDCWD, root.c_str(), AT_SYMLINK_NOFOLLOW,
              STATX_TYPE | STATX_INO | STATX_BTIME, &metadata) != 0 ||
      !S_ISDIR(metadata.stx_mode) || !(metadata.stx_mask & STATX_BTIME))
    throw std::runtime_error(
        "The source filesystem cannot provide a stable workspace identity");
  const auto identity =
      Json::array({principal, root.generic_string(), metadata.stx_dev_major,
                   metadata.stx_dev_minor, metadata.stx_ino,
                   metadata.stx_btime.tv_sec, metadata.stx_btime.tv_nsec});
#elif defined(__APPLE__)
  struct stat metadata{};
  if (::lstat(root.c_str(), &metadata) != 0 || !S_ISDIR(metadata.st_mode))
    throw std::runtime_error("The source workspace is unavailable or changed");
  const auto identity = Json::array(
      {principal, root.generic_string(),
       static_cast<std::uint64_t>(metadata.st_dev),
       static_cast<std::uint64_t>(metadata.st_ino),
       metadata.st_birthtimespec.tv_sec, metadata.st_birthtimespec.tv_nsec});
#else
  (void)principal;
  (void)root;
  throw std::runtime_error(
      "Stable local workspace identity is unavailable on this host");
  const Json identity;
#endif
  return workspace_file_content_sha256(identity.dump());
}
#if defined(_WIN32)
using PublicationLock = detail::windows::FileLock;
#else
class PublicationLock final {
public:
  explicit PublicationLock(const std::filesystem::path &path)
      : file_(::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC,
                     0600)) {
    struct stat metadata{};
    if (file_.value < 0 || ::fstat(file_.value, &metadata) != 0 ||
        !S_ISREG(metadata.st_mode) || metadata.st_uid != ::geteuid() ||
        metadata.st_nlink != 1 || (metadata.st_mode & 0077) != 0 ||
        ::flock(file_.value, LOCK_EX) != 0)
      throw std::runtime_error("The workspace binding lock is unavailable");
  }

private:
  detail::TaskFileDescriptor file_;
};
#endif
std::string record_name(const std::string &binding) {
  if (binding.empty() || binding.size() > 128 ||
      binding.find('\0') != std::string::npos)
    throw std::invalid_argument("Invalid workspace task binding");
  return workspace_file_content_sha256(binding) + ".json";
}
Json serialized(const HandsWorkspaceBinding &binding) {
  return {{"bindingId", binding.binding_id},
          {"taskId", binding.task_id},
          {"grantId", binding.grant_id},
          {"sourceId", binding.source_id},
          {"endpoint", detail::path_bytes(binding.endpoint)},
          {"handsUid", binding.hands_uid}};
}
HandsWorkspaceBinding parsed(const Json &value) {
  HandsWorkspaceBinding binding{
      value.at("bindingId").get<std::string>(),
      value.at("taskId").get<std::string>(),
      value.at("grantId").get<std::string>(),
      value.at("sourceId").get<std::string>(),
      detail::path_from_bytes(value.at("endpoint").get<std::string>()),
      value.at("handsUid").get<std::uint64_t>()};
  record_name(binding.binding_id);
  if (binding.task_id.empty() || binding.grant_id.empty() ||
      binding.source_id.empty())
    throw std::invalid_argument(
        "The task binding requires source and grant identity");
  return binding;
}
} // namespace
HandsWorkspace::HandsWorkspace(std::filesystem::path private_bindings,
                               std::string principal,
                               std::filesystem::path source_root)
    : principal_(std::move(principal)),
      source_root_(checked_root(source_root)) {
  if (principal_.empty() || principal_.find('\0') != std::string::npos ||
      !private_bindings.is_absolute() ||
      private_bindings.native().find(std::filesystem::path::value_type{}) !=
          std::string::npos ||
      std::filesystem::is_symlink(
          std::filesystem::symlink_status(private_bindings)))
    throw std::invalid_argument(
        "Workspace routing requires a verified principal and private state");
  if (std::filesystem::is_directory(
          std::filesystem::symlink_status(source_root_)))
    source_id_ = source_identity(principal_, source_root_);
  directory_ = private_bindings / workspace_file_content_sha256(principal_);
#if defined(_WIN32)
  detail::windows::private_directory(private_bindings);
  detail::windows::private_directory(directory_);
#else
  if (std::filesystem::create_directories(private_bindings))
    std::filesystem::permissions(private_bindings,
                                 std::filesystem::perms::owner_all);
  for (const auto &path : {private_bindings, directory_}) {
    if (std::filesystem::create_directory(path))
      std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    struct stat metadata{};
    if (::lstat(path.c_str(), &metadata) != 0 || !S_ISDIR(metadata.st_mode) ||
        metadata.st_uid != ::geteuid() || (metadata.st_mode & 0077) != 0)
      throw std::runtime_error(
          "Workspace routing state must use private owner folders");
  }
#endif
}
const std::string &HandsWorkspace::SourceId() const noexcept {
  return source_id_;
}
void HandsWorkspace::CheckSource() const {
  if (source_id_.empty() ||
      source_identity(principal_, source_root_) != source_id_)
    throw std::runtime_error(
        "Reopen the coding task after its source folder changes");
}
HandsWorkspaceBinding
HandsWorkspace::Find(const std::string &binding_id) const {
  const auto record = Json::parse(
      TaskFile(directory_, record_name(binding_id), {}).read_bytes(16384));
  if (record.at("version") != 1 || record.at("principal") != principal_ ||
      record.at("sourceRoot") != detail::path_bytes(source_root_))
    throw std::runtime_error(
        "The workspace task belongs to another source or principal");
  const auto binding = parsed(record.at("binding"));
  if (binding.binding_id != binding_id ||
      binding.binding_id != hands_binding_id(principal_, binding.task_id,
                                             binding.grant_id,
                                             binding.source_id))
    throw std::runtime_error(
        "The workspace task has another binding or source identity");
  return binding;
}
std::optional<HandsWorkspaceBinding> HandsWorkspace::Current() const {
  CheckSource();
  const auto current_name = "current-" + source_id_ + ".json";
  if (!TaskFile::exists(directory_, current_name, {}))
    return std::nullopt;
  const auto current =
      Json::parse(TaskFile(directory_, current_name, {}).read_bytes(1024));
  const auto binding = Find(current.at("bindingId").get<std::string>());
  if (binding.source_id != source_id_)
    throw std::runtime_error(
        "The selected task names another source workspace");
  return binding;
}
void HandsWorkspace::Publish(const HandsWorkspaceBinding &binding) {
  CheckSource();
  const auto checked = parsed(serialized(binding));
  if (checked.binding_id != hands_binding_id(principal_, checked.task_id,
                                             checked.grant_id,
                                             checked.source_id))
    throw std::runtime_error(
        "The task binding identity does not match its retained grant");
  if (checked.source_id != source_id_)
    throw std::runtime_error("The task binding names another source workspace");
  LocalHandsClient client(checked.endpoint, checked.hands_uid,
                          checked.binding_id);
  const auto scope =
      client.Call("scope_state", Json::object(), std::chrono::seconds(3));
  if (scope.at("principal") != principal_ ||
      scope.at("taskId") != checked.task_id ||
      scope.at("grantId") != checked.grant_id ||
      scope.at("sourceId") != source_id_ || scope.at("stopped") != false)
    throw std::runtime_error(
        "The Hands scope does not match this active Head task grant");
  const Json value{{"version", 1},
                   {"principal", principal_},
                   {"sourceRoot", detail::path_bytes(source_root_)},
                   {"binding", serialized(checked)}};
  const auto name = record_name(checked.binding_id);
  const PublicationLock publication(directory_ / (name + ".lock"));
  CheckSource();
  if (value.dump().size() > 16384)
    throw std::runtime_error("The workspace binding exceeds its byte limit");
  if (TaskFile::exists(directory_, name, {}) &&
      Json::parse(TaskFile(directory_, name, {}).read_bytes(16384)) != value)
    throw std::runtime_error(
        "An existing task binding cannot change its owner or grant");
  TaskFile::write(directory_, name, value.dump(), {});
  TaskFile::write(directory_, "current-" + source_id_ + ".json",
                  Json{{"bindingId", checked.binding_id}}.dump(), {});
}
Json HandsWorkspace::Call(const std::string &binding_id,
                          const std::string &operation, const Json &request,
                          std::chrono::milliseconds timeout,
                          std::stop_token stop) const {
  if (stop.stop_requested())
    throw std::runtime_error("The local execution observation was cancelled");
  const auto binding = Find(binding_id);
  LocalHandsClient client(binding.endpoint, binding.hands_uid,
                          binding.binding_id);
  return client.Call(operation, request, timeout, stop);
}
} // namespace naim::execution
