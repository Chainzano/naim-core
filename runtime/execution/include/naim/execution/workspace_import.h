#pragma once
#include "naim/execution/task_copy.h"
#include "naim/execution/workspace_files.h"
#include <memory>

namespace naim::execution {
bool is_workspace_import_operation(std::string_view);
// Only the authenticated WorkspaceOwnerServer constructs this file importer.
// Its roots and principal are host configuration, never model/client paths.
// Bytes use the existing journaled WorkspaceFiles upload protocol.
class WorkspaceImports final {
public:
  WorkspaceImports(std::filesystem::path private_state,
                   std::filesystem::path owner_source_root,
                   std::filesystem::path logical_source_root,
                   std::string principal, TaskCopyLimits = {},
                   std::size_t retained_imports = 128);
  ~WorkspaceImports();
  WorkspaceImports(const WorkspaceImports &) = delete;
  WorkspaceImports &operator=(const WorkspaceImports &) = delete;
  Json Call(const std::string &operation, const Json &argument, bool approved);
  const std::filesystem::path &ProtectedRoot() const;
  // A retained source is admitted only for this principal and committed ID.
  bool IsCommittedSource(const std::filesystem::path &) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
} // namespace naim::execution
