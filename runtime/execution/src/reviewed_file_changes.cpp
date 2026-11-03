#include "naim/execution/reviewed_file_changes.h"
#include "naim/execution/binary_codec.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/detail/task_file_descriptor.h"
#include "naim/execution/workspace_file_protocol.h"
#include <array>
#include <openssl/rand.h>
#include <stdexcept>
#if defined(_WIN32)
#include "naim/execution/detail/windows_support.h"
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace naim::execution {
namespace {
void identifier(const std::string &id) {
  if (id.size() != 32 ||
      id.find_first_not_of("0123456789abcdef") != std::string::npos)
    throw std::invalid_argument("Invalid file review identity");
}
std::string nonce() {
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), bytes.size()) != 1)
    throw std::runtime_error("File review entropy is unavailable");
  std::string result;
  constexpr char hex[] = "0123456789abcdef";
  for (const auto value : bytes) {
    result += hex[value >> 4];
    result += hex[value & 15];
  }
  return result;
}
class ReviewLock final {
public:
  explicit ReviewLock(const std::filesystem::path &path) {
#if !defined(_WIN32)
    file_.value =
        ::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    struct stat state{};
    if (file_.value < 0 || ::fstat(file_.value, &state) != 0 ||
        !S_ISREG(state.st_mode) || state.st_uid != ::geteuid() ||
        state.st_nlink != 1 || (state.st_mode & 0077) != 0 ||
        ::flock(file_.value, LOCK_EX) != 0)
      throw std::runtime_error("The file review journal is unavailable");
#else
    namespace win = detail::windows;
    win::PrivateSecurity security;
    file_.reset(
        CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | WRITE_DAC,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, security.attributes(),
                    OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file_ || win::information(file_.get()).nNumberOfLinks != 1)
      throw std::runtime_error("The file review journal is unavailable");
    win::secure(file_.get());
    OVERLAPPED offset{};
    if (!LockFileEx(file_.get(), LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, MAXDWORD,
                    &offset))
      win::fail("The file review journal could not be locked");
#endif
  }

private:
#if defined(_WIN32)
  detail::windows::Handle file_;
#else
  detail::TaskFileDescriptor file_;
#endif
};
Json permissions(std::optional<unsigned> value) {
  return value ? Json(*value) : Json(nullptr);
}
} // namespace
struct ReviewedFileChanges::Impl {
  std::filesystem::path records;
  std::string principal, binding;
  ReviewedFileLimits limits;
  WorkspaceFiles files;
  Impl(std::filesystem::path source, std::filesystem::path state,
       std::string user, std::string scope, TaskFilePolicy policy,
       ReviewedFileLimits bounds)
      : records(state / "reviews"), principal(std::move(user)),
        binding(std::move(scope)), limits(bounds),
        files(std::move(source), state / "files", principal, std::move(policy),
              WorkspaceFileLimits{.file_bytes = bounds.file_bytes}) {
    if (binding.empty() || !limits.file_bytes ||
        limits.file_bytes > 8 * 1024 * 1024 || !limits.storage_bytes ||
        !limits.records)
      throw std::invalid_argument("Invalid file review configuration");
#if defined(_WIN32)
    detail::windows::private_directory(records);
#else
    if (std::filesystem::create_directory(records))
      std::filesystem::permissions(records, std::filesystem::perms::owner_all);
    if (std::filesystem::canonical(records) != records ||
        (std::filesystem::status(records).permissions() &
         (std::filesystem::perms::group_all |
          std::filesystem::perms::others_all)) != std::filesystem::perms::none)
      throw std::runtime_error("File reviews require private owner storage");
#endif
  }
  Json read(const std::string &id) const {
    identifier(id);
    auto value = Json::parse(TaskFile(records, id + ".json", {})
                                 .read_bytes(2 * limits.file_bytes + 65536));
    if (value.at("version") != 1 || value.at("reviewId") != id ||
        value.at("principal") != principal || value.at("binding") != binding)
      throw std::runtime_error("This file review belongs to another task");
    return value;
  }
  void save(const Json &record) {
    TaskFile::write(records, record.at("reviewId").get<std::string>() + ".json",
                    record.dump(), {});
  }
  FileSaveRequest intent(const Json &record) const {
    const auto &target = record.at("target");
    return {record.at("reviewId").get<std::string>(),
            record.at("expectedRevision").get<std::string>(),
            decode_binary_base64(target.at("bytes").get<std::string>(),
                                 limits.file_bytes),
            target.at("exists").get<bool>(),
            target.at("permissions").is_null()
                ? std::nullopt
                : std::optional<unsigned>(
                      target.at("permissions").get<unsigned>())};
  }
  Json finish(Json &record, const FileSaveReceipt &receipt) {
    Json result{{"status", "ok"},
                {"reviewId", receipt.operation_id},
                {"taskBindingId", binding},
                {"executionFinished", receipt.execution_finished},
                {"effect", receipt.effect == FileSaveEffect::Applied ? "applied"
                           : receipt.effect == FileSaveEffect::NotApplied
                               ? "not_applied"
                               : "unknown"},
                {"message", receipt.error}};
    if (receipt.readback)
      result["file"] = {
          {"revision", receipt.readback->revision},
          {"exists", receipt.readback->exists},
          {"sha256", workspace_file_content_sha256(receipt.readback->bytes)},
          {"permissions", permissions(receipt.readback->permissions)}};
    record["phase"] = "finished";
    record["result"] = result;
    // The file owner retains checkpoint bytes and the immutable save intent.
    // Keep this small terminal receipt; do not duplicate its target bytes.
    record.erase("target");
    save(record);
    return result;
  }
};
ReviewedFileChanges::ReviewedFileChanges(std::filesystem::path source,
                                         std::filesystem::path state,
                                         std::string principal,
                                         std::string binding,
                                         TaskFilePolicy policy,
                                         ReviewedFileLimits limits)
    : impl_(std::make_unique<Impl>(std::move(source), std::move(state),
                                   std::move(principal), std::move(binding),
                                   std::move(policy), limits)) {}
ReviewedFileChanges::~ReviewedFileChanges() = default;
FileVersion ReviewedFileChanges::Read(const std::filesystem::path &path) {
  return impl_->files.Read(path);
}
Json ReviewedFileChanges::Prepare(const std::filesystem::path &path,
                                  const FileVersion &expected_source,
                                  const FileVersion &target) {
  auto &owner = *impl_;
  const ReviewLock lock(owner.records / "review.lock");
  if (target.bytes.size() > owner.limits.file_bytes ||
      target.revision.empty() || (target.exists && !target.permissions) ||
      (!target.exists && (!target.bytes.empty() || target.permissions)) ||
      (target.permissions && *target.permissions > 0777))
    throw std::invalid_argument(
        "The reviewed target has invalid bytes or permissions");
  if (owner.files.Read(path) != expected_source)
    return {{"status", "conflict"},
            {"message",
             "The original changed during review. Refresh the comparison."}};
  const auto id = nonce();
  Json record{
      {"version", 1},
      {"reviewId", id},
      {"principal", owner.principal},
      {"binding", owner.binding},
      {"phase", "reviewed"},
      {"pathBase64", encode_binary_base64(detail::native_path_bytes(path))},
      {"expectedRevision", expected_source.revision},
      {"target",
       {{"bytes", encode_binary_base64(target.bytes)},
        {"exists", target.exists},
        {"permissions", permissions(target.permissions)}}}};
  const auto charge = record.dump().size();
  std::uintmax_t used = 0;
  std::size_t count = 0;
  for (const auto &entry : std::filesystem::directory_iterator(owner.records)) {
    if (entry.path().extension() != ".json")
      continue;
    ++count;
    const auto size =
        TaskFile(owner.records, entry.path().filename(), {}).size();
    if (used > owner.limits.storage_bytes ||
        size > owner.limits.storage_bytes - used)
      return {{"status", "unavailable"},
              {"code", "review_storage_limit"},
              {"message", "The task file review journal is full."}};
    used += size;
  }
  if (count >= owner.limits.records || used > owner.limits.storage_bytes ||
      charge > owner.limits.storage_bytes - used)
    return {{"status", "unavailable"},
            {"code", "review_storage_limit"},
            {"message", "The task file review journal is full."}};
  if (TaskFile::exists(owner.records, id + ".json", {}))
    throw std::runtime_error("File review identity collision");
  owner.save(record);
  return {{"status", "ok"},
          {"reviewId", id},
          {"taskBindingId", owner.binding},
          {"policy",
           {{"fileBytes", owner.limits.file_bytes},
            {"storageBytes", owner.limits.storage_bytes},
            {"records", owner.limits.records}}}};
}
Json ReviewedFileChanges::Apply(const std::string &id) {
  auto &owner = *impl_;
  const ReviewLock lock(owner.records / "review.lock");
  auto record = owner.read(id);
  if (record.at("phase") == "finished")
    return record.at("result");
  const auto path = detail::path_from_bytes(
      decode_binary_base64(record.at("pathBase64").get<std::string>()));
  const auto intent = owner.intent(record);
  if (record.at("phase") != "reviewed")
    return owner.finish(record, owner.files.Abandon(path, intent));
  record["phase"] = "admitted";
  owner.save(record); // Persist the immutable intent before any source write.
  return owner.finish(record, owner.files.Save(path, intent));
}
Json ReviewedFileChanges::Check(const std::string &id) {
  auto &owner = *impl_;
  const ReviewLock lock(owner.records / "review.lock");
  auto record = owner.read(id);
  if (record.at("phase") == "finished")
    return record.at("result");
  const auto path = detail::path_from_bytes(
      decode_binary_base64(record.at("pathBase64").get<std::string>()));
  return owner.finish(record, owner.files.Abandon(path, owner.intent(record)));
}
} // namespace naim::execution
