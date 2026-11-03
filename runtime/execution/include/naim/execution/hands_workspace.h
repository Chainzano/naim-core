#pragma once
#include "naim/execution/local_hands.h"
#include <optional>
#include <stop_token>

namespace naim::execution {
struct HandsWorkspaceBinding {
  std::string binding_id, task_id, grant_id, source_id;
  std::filesystem::path endpoint;
  std::uint64_t hands_uid = 0;
};

// Head-owned routing records, not a grant issuer. The caller has already
// authorized this principal and source folder. A view pins binding_id and
// retains access to that owner when another task becomes the current view.
class HandsWorkspace final {
public:
  HandsWorkspace(std::filesystem::path private_bindings, std::string principal,
                 std::filesystem::path source_root);
  const std::string &SourceId() const noexcept;
  std::optional<HandsWorkspaceBinding> Current() const;
  HandsWorkspaceBinding Find(const std::string &binding_id) const;
  void Publish(const HandsWorkspaceBinding &binding);
  Json Call(const std::string &binding_id, const std::string &operation,
            const Json &request, std::chrono::milliseconds timeout,
            std::stop_token stop = {}) const;

private:
  std::filesystem::path directory_;
  std::string principal_, source_id_;
  void CheckSource() const;
  std::filesystem::path source_root_;
};
} // namespace naim::execution
