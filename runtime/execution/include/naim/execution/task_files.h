#pragma once
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace naim::execution {
enum class TaskFileKind { Regular, Directory, SymbolicLink, Special };
struct TaskFileEntry {
  std::filesystem::path path;
  TaskFileKind kind = TaskFileKind::Special;
  std::uintmax_t size = 0;
  unsigned mode = 0;
  std::filesystem::path link_target;
  std::size_t depth = 0;
};
// Constructed by the execution owner. This policy is not a tool argument.
struct TaskFilePolicy {
  std::vector<std::filesystem::path> protected_paths;
  std::stop_token cancellation;
  bool allow_hard_links = false;
  // Native picker grant identity. Checked on the opened root descriptor,
  // before a relative descriptor walk can access its contents.
  std::optional<std::string> expected_root_identity{};
  // Trusted native broker checks current lease/grant immediately before an
  // original entry changes. Throwing aborts the effect and removes temp data.
  std::function<void()> before_effect{};
  std::function<bool()> cancellation_probe{};
  // Private owner logs can keep a write handle after collection ends. The
  // caller must establish completion; reads still check size and write time.
  bool allow_concurrent_writes = false;
};
// The opened inode stays pinned while a parser or stream reads its fd path.
class TaskFile {
public:
  TaskFile(const std::filesystem::path &root,
           const std::filesystem::path &target, const TaskFilePolicy &policy);
  ~TaskFile();
  TaskFile(const TaskFile &) = delete;
  TaskFile &operator=(const TaskFile &) = delete;
  static std::string RootIdentity(const std::filesystem::path &root);
  std::filesystem::path descriptor_path() const;
  // The caller owns this binary descriptor. It refers to the pinned file,
  // including on systems without /proc/self/fd or /dev/fd.
  int duplicate_descriptor() const;
  std::uintmax_t size() const;
  unsigned mode() const;
  std::string content_sha256(std::uintmax_t max_bytes) const;
  std::string read_bytes(std::uintmax_t max_bytes) const;
  void copy_to_private(const std::filesystem::path &destination,
                       std::uintmax_t max_bytes) const;
  static bool exists(const std::filesystem::path &root,
                     const std::filesystem::path &target,
                     const TaskFilePolicy &policy);
  static void copy_from_private(const std::filesystem::path &root,
                                const std::filesystem::path &target,
                                const std::filesystem::path &source,
                                const TaskFilePolicy &policy,
                                std::uintmax_t max_bytes,
                                std::optional<unsigned> permissions = {});
  // The callback returns whether a directory should be expanded. Names are
  // obtained through pinned directory descriptors; symbolic links are skipped.
  using Visitor = std::function<bool(const std::filesystem::path &, bool,
                                     std::uintmax_t, std::size_t)>;
  static void visit(const std::filesystem::path &root,
                    const std::filesystem::path &target,
                    const TaskFilePolicy &policy, const Visitor &visitor);
  // Reports links without following them. This permits an exact private task
  // copy to preserve link topology and reject unsupported special files.
  using EntryVisitor = std::function<bool(const TaskFileEntry &)>;
  static void visit_entries(const std::filesystem::path &root,
                            const std::filesystem::path &target,
                            const TaskFilePolicy &policy,
                            const EntryVisitor &visitor);
  static void write(const std::filesystem::path &root,
                    const std::filesystem::path &target,
                    const std::string &content, const TaskFilePolicy &policy,
                    std::optional<unsigned> permissions = {});
  static void create_directory(const std::filesystem::path &root,
                               const std::filesystem::path &target,
                               const TaskFilePolicy &policy);
  // Renames an entry without replacing any existing destination.
  static void rename(const std::filesystem::path &root,
                     const std::filesystem::path &target,
                     const std::filesystem::path &destination,
                     const TaskFilePolicy &policy);
  static void remove(const std::filesystem::path &root,
                     const std::filesystem::path &target,
                     const TaskFilePolicy &policy);

private:
  int descriptor_ = -1;
  std::stop_token cancellation_;
  std::function<bool()> cancellation_probe_;
#if defined(_WIN32)
  std::vector<void *> directory_handles_;
  mutable std::filesystem::path snapshot_directory_;
#endif
};
} // namespace naim::execution
