#include "naim/execution/workspace_task_router.h"
#include "naim/execution/detail/path_codec.h"
#include "naim/execution/hands_workspace.h"
#include "naim/execution/process_protocol.h"
#include "naim/execution/workspace_file_protocol.h"
#include <algorithm>
#include <stdexcept>

namespace naim::execution {
WorkspaceTaskRouter::WorkspaceTaskRouter(WorkspaceTaskHostConfig config,
                                         std::filesystem::path source,
                                         TaskFilePolicy policy)
    : config_(std::move(config)), source_(std::move(source)),
      policy_(std::move(policy)), host_(config_) {}

Json WorkspaceTaskRouter::Call(const std::string &operation,
                               const Json &argument, const std::string &binding,
                               bool approved, std::chrono::milliseconds timeout,
                               std::stop_token stop) {
  if (!argument.is_object() || timeout <= std::chrono::milliseconds::zero() ||
      timeout > std::chrono::seconds(30))
    throw std::invalid_argument(
        "Invalid workspace operation or observation timeout");
  if (stop.stop_requested())
    throw std::runtime_error("The task observation was cancelled");
  auto policy = policy_;
  policy.cancellation = stop;
  const bool provision = operation == "scope_prepare" ||
                         operation == "scope_create" ||
                         operation == "scope_creation_state" ||
                         operation == "scope_cancel_creation";
  if (provision) {
    if (!binding.empty())
      throw std::invalid_argument(
          "Task creation cannot select an existing binding");
    if (operation == "scope_creation_state")
      return host_.State(argument.at("operationId").get<std::string>());
    if (operation == "scope_cancel_creation")
      return host_.Cancel(argument.at("operationId").get<std::string>());
    const auto mode = argument.value("access", std::string("change"));
    if (mode != "change" && mode != "observe")
      throw std::invalid_argument("Select observe or change task access");
    const auto access = mode == "change" ? ProcessResourceAccess::Change
                                         : ProcessResourceAccess::Observe;
    if (operation == "scope_prepare")
      return host_.Prepare(source_, access);
    if (!approved)
      throw std::runtime_error(
          "Review the source and grant task access before creation");
    return host_.Create(source_, argument.at("sourceId").get<std::string>(),
                        argument.at("operationId").get<std::string>(), access,
                        std::move(policy));
  }
  HandsWorkspace owner(config_.bindings_directory, config_.principal, source_);
  if (operation == "scope_bind") {
    if (!binding.empty() || !argument.empty())
      throw std::invalid_argument(
          "Task selection takes no binding or arguments");
    const auto current = owner.Current();
    if (!current)
      return {{"status", "unavailable"},
              {"message", "Open an authorized coding task on this workspace"}};
    auto result =
        owner.Call(current->binding_id, "scope_state", Json::object(),
                   std::min(timeout, std::chrono::milliseconds(5000)), stop);
    result["taskBindingId"] = current->binding_id;
    return result;
  }
  if (binding.empty())
    throw std::invalid_argument(
        "Select a coding task before using its process or files");
  if (operation == "scope_release" || operation == "scope_file_preview" ||
      operation == "scope_file_apply" ||
      operation == "scope_file_apply_state") {
    const auto selected = owner.Find(binding);
    if (operation == "scope_release") {
      if (!argument.empty())
        throw std::invalid_argument("Task release has no request fields");
      return host_.Stop(selected.task_id, binding);
    }
    if (operation != "scope_file_preview") {
      if (operation == "scope_file_apply" && !approved)
        throw std::runtime_error(
            "Review changes before applying them to the original project");
      return host_.ApplyFile(
          selected.task_id, binding, argument.at("reviewId").get<std::string>(),
          operation == "scope_file_apply_state", std::move(policy));
    }
    const auto comparison =
        argument.value("comparison", std::string("task_start"));
    if (comparison != "task_start" && comparison != "original")
      throw std::invalid_argument("Select task_start or original comparison");
    return host_.Preview(
        selected.task_id, binding,
        detail::path_from_bytes(argument.at("path").get<std::string>()),
        std::move(policy), comparison == "original");
  }
  if (operation != "scope_state" && operation != "scope_stop" &&
      !is_process_session_operation(operation) &&
      !is_workspace_file_operation(operation))
    throw std::invalid_argument("This operation cannot use a task binding");
  return owner.Call(binding, operation, argument, timeout, stop);
}
} // namespace naim::execution
