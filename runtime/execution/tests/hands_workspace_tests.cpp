#include "naim/execution/hands_workspace.h"
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

using namespace naim::execution;
using namespace std::chrono_literals;
namespace {
int checks = 0;
void expect(bool value, const char *message) {
  ++checks;
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F call, const char *message) {
  bool denied = false;
  try {
    call();
  } catch (const std::exception &) {
    denied = true;
  }
  expect(denied, message);
}
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    char pattern[] = "/tmp/naim-routing-XXXXXX";
    const auto created = ::mkdtemp(pattern);
    if (!created)
      throw std::runtime_error("Cannot create workspace routing fixture");
    root = std::filesystem::canonical(created);
    std::filesystem::create_directory(root / "source");
    std::filesystem::create_directory(root / "other");
  }
  ~Scratch() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
};
} // namespace
int main() {
  try {
    Scratch scratch;
    const auto source = scratch.root / "source";
    const auto storage = scratch.root / "routes";
    HandsWorkspace owner(storage, "alice", source);
    expect(!owner.Current(), "A new workspace invented an active coding task");
    HandsWorkspaceBinding first{"first-binding-0001",
                                "first-task",
                                "first-grant",
                                owner.SourceId(),
                                scratch.root / "first-rpc",
                                static_cast<std::uint64_t>(::geteuid())};
    auto second = first;
    second.binding_id = "second-binding-0001";
    second.task_id = "second-task";
    second.grant_id = "second-grant";
    second.endpoint = scratch.root / "second-rpc";
    first.binding_id = hands_binding_id("alice", first.task_id, first.grant_id,
                                        first.source_id);
    second.binding_id = hands_binding_id("alice", second.task_id,
                                         second.grant_id, second.source_id);
    const auto dispatch = [&](const HandsWorkspaceBinding &binding) {
      return [binding](const std::string &operation, const Json &) -> Json {
        if (operation == "scope_state")
          return {{"principal", "alice"},
                  {"taskId", binding.task_id},
                  {"grantId", binding.grant_id},
                  {"sourceId", binding.source_id},
                  {"stopped", false}};
        return {{"owner", binding.task_id}, {"operation", operation}};
      };
    };
    LocalHandsServer first_server(first.endpoint, ::geteuid(), first.binding_id,
                                  dispatch(first));
    LocalHandsServer second_server(second.endpoint, ::geteuid(),
                                   second.binding_id, dispatch(second));
    owner.Publish(first);
    expect(owner.Current()->binding_id == first.binding_id,
           "The published coding task was not selected");
    owner.Publish(second);
    expect(owner.Current()->binding_id == second.binding_id,
           "The new coding task was not selected");
    expect(
        owner.Call(first.binding_id, "echo", Json::object(), 1s).at("owner") ==
            first.task_id,
        "Changing the current task redirected an existing view");
    expect(
        owner.Call(second.binding_id, "echo", Json::object(), 1s).at("owner") ==
            second.task_id,
        "The selected task used another process owner");
    HandsWorkspace restored(storage, "alice", source);
    expect(restored.Current()->binding_id == second.binding_id &&
               restored.Find(first.binding_id).task_id == first.task_id,
           "Head restart lost the pinned or selected owner");
    HandsWorkspace other_user(storage, "bob", source);
    rejects([&] { other_user.Find(first.binding_id); },
            "Another principal obtained the task route");
    HandsWorkspace other_source(storage, "alice", scratch.root / "other");
    rejects([&] { other_source.Find(first.binding_id); },
            "Another source obtained the task route");
    auto forged = first;
    forged.grant_id = "another-grant";
    rejects([&] { owner.Publish(forged); },
            "The Head route accepted a different grant from the service");
    forged = first;
    forged.source_id = other_source.SourceId();
    rejects([&] { owner.Publish(forged); },
            "A binding replaced its source identity");
    std::filesystem::rename(source, scratch.root / "old-source");
    std::filesystem::create_directory(source);
    expect(
        owner.Call(first.binding_id, "echo", Json::object(), 1s).at("owner") ==
            first.task_id,
        "A source-folder change lost an explicitly pinned private task");
    HandsWorkspace replaced(storage, "alice", source);
    expect(!replaced.Current(),
           "A replacement folder inherited the previous task selection");
    expect(replaced.Call(first.binding_id, "scope_stop", Json::object(), 1s)
                   .at("owner") == first.task_id,
           "A changed source folder blocked stopping its original task");
    std::filesystem::remove(source);
    HandsWorkspace missing(storage, "alice", source);
    expect(missing.Call(first.binding_id, "process_stop", Json::object(), 1s)
                   .at("owner") == first.task_id,
           "A missing source folder blocked stopping its original process");
    expect(missing.Call(first.binding_id, "echo", Json::object(), 1s)
                   .at("owner") == first.task_id,
           "A missing original folder prevented recovery of its private task");
    std::cout << "Head workspace routing: " << checks << " checks PASS\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
