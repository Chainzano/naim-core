#include "naim/execution/binary_codec.h"
#include "naim/execution/hands_workspace.h"
#include "naim/execution/workspace_file_protocol.h"
#include "naim/execution/workspace_owner.h"
#include <iostream>
#include <thread>
#include <unistd.h>

using namespace naim::execution;
using namespace std::chrono_literals;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F call) {
  bool rejected = false;
  try {
    call();
  } catch (const std::exception &) {
    rejected = true;
  }
  expect(rejected, "The workspace owner crossed its authority boundary");
}
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    char pattern[] = "/tmp/naim-owner-XXXXXX";
    const auto created = ::mkdtemp(pattern);
    if (!created)
      throw std::runtime_error("Cannot create workspace owner fixture");
    root = std::filesystem::canonical(created);
    for (const auto *name :
         {"sources", "state", "bindings", "runtime", "rpc"}) {
      std::filesystem::create_directory(root / name);
      std::filesystem::permissions(root / name,
                                   std::filesystem::perms::owner_all);
    }
    for (const auto *name : {"first", "second"})
      std::filesystem::create_directory(root / "sources" / name);
  }
  ~Scratch() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
  WorkspaceOwnerConfig Config() const {
    WorkspaceOwnerConfig config;
    config.endpoint = root / "rpc/owner";
    config.head_uid = ::geteuid();
    config.tasks.private_state = root / "state";
    config.tasks.bindings_directory = root / "bindings";
    config.tasks.runtime_root = root / "runtime";
    config.tasks.service_executable = "/missing/naim-hands-linux";
    config.tasks.sandbox_launcher = "/missing/bwrap";
    config.sources.push_back({"/client/projects", root / "sources"});
    config.source_owners = 4;
    return config;
  }
};
void boundary_checks() {
  Scratch scratch;
  auto config = scratch.Config();
  const auto source = scratch.root / "sources/first";
  HandsWorkspace routing(config.tasks.bindings_directory, "alice", source);
  HandsWorkspaceBinding binding{"",
                                "fixture-task",
                                "fixture-grant",
                                routing.SourceId(),
                                scratch.root / "rpc/task",
                                static_cast<std::uint64_t>(::geteuid())};
  binding.binding_id = hands_binding_id("alice", binding.task_id,
                                        binding.grant_id, binding.source_id);
  LocalHandsServer task(
      binding.endpoint, ::geteuid(), binding.binding_id,
      [binding](const auto &operation, const auto &argument) -> Json {
        if (operation == "scope_state")
          return {{"principal", "alice"},
                  {"taskId", binding.task_id},
                  {"grantId", binding.grant_id},
                  {"sourceId", binding.source_id},
                  {"stopped", false}};
        return {{"operation", operation}, {"argument", argument}};
      });
  routing.Publish(binding);
  auto server = std::make_unique<WorkspaceOwnerServer>(config);
  WorkspaceOwnerClient client(config.endpoint, ::geteuid());
  auto call =
      [&](const std::string &operation, const Json &argument = Json::object(),
          const std::string &selected = std::string{}, bool approved = false,
          const std::string &principal = "alice",
          const std::filesystem::path &path = "/client/projects/first") {
        return client.Call(principal, path, operation, argument, selected,
                           approved, 3s);
      };
  expect(call("scope_bind").at("taskBindingId") == binding.binding_id,
         "The mapped source did not select its retained task");
  const Json exact{{"path", "name with spaces.txt"}, {"literal", "a\r\nб\n"}};
  expect(call("file_read", exact, binding.binding_id).at("argument") == exact,
         "The owner envelope changed operation bytes");
  rejects([&] { call("file_read", exact); });
  rejects([&] { call("file_read", exact, binding.binding_id, false, "bob"); });
  rejects([&] {
    call("file_read", exact, binding.binding_id, false, "alice",
         "/client/projects/second");
  });
  rejects([&] { call("deploy", {}, binding.binding_id); });
  rejects([&] {
    call("scope_file_apply", {{"reviewId", "unapproved"}}, binding.binding_id);
  });
  rejects([&] {
    call("scope_create", {{"sourceId", "x"}, {"operationId", "create"}});
  });
  for (const auto *path :
       {"/etc", "/client/projects-other", "/client/projects/../private"})
    rejects([&] { call("scope_bind", {}, "", false, "alice", path); });
  std::filesystem::create_directory_symlink(scratch.root / "state",
                                            scratch.root / "sources/link");
  rejects([&] {
    call("scope_bind", {}, "", false, "alice", "/client/projects/link");
  });
  rejects([&] {
    WorkspaceOwnerClient wrong_uid(config.endpoint, ::geteuid() + 1);
    wrong_uid.Call("alice", "/client/projects/first", "scope_bind", {}, "",
                   false, 1s);
  });
  std::stop_source cancelled;
  cancelled.request_stop();
  rejects([&] {
    client.Call("alice", "/client/projects/first", "scope_bind", {}, "", false,
                1s, cancelled.get_token());
  });
  // The proxy can restart without publishing a new task or replaying a call.
  server.reset();
  server = std::make_unique<WorkspaceOwnerServer>(config);
  expect(call("scope_bind").at("taskBindingId") == binding.binding_id,
         "Proxy restart replaced the retained execution owner");
  std::filesystem::remove(source);
  expect(call("file_read", exact, binding.binding_id).at("argument") == exact,
         "Source removal lost access to the private retained task");
}
void device_import_checks() {
  Scratch scratch;
  const auto config = scratch.Config();
  auto server = std::make_unique<WorkspaceOwnerServer>(config);
  WorkspaceOwnerClient client(config.endpoint, ::geteuid());
  auto call = [&](const std::string &operation, Json argument = Json::object(),
                  bool approved = false, const std::string &principal = "alice",
                  const std::filesystem::path &source = "/client/projects") {
    return client.Call(principal, source, operation, argument, "", approved,
                       3s);
  };
  const std::string content = "#!/bin/sh\r\nprintf 'Привет'\n";
  const Json manifest{
      {"schema", "maglev.device-project-manifest.v1"},
      {"format", "file_tree"},
      {"resourceIdentity", "selected-device-root"},
      {"entries",
       Json::array(
           {{{"path", "src"}, {"kind", "directory"}, {"permissions", 0755}},
            {{"path", "src/имя с пробелом\n.sh"},
             {"kind", "file"},
             {"size", content.size()},
             {"sha256", workspace_file_content_sha256(content)},
             {"permissions", 0755}},
            {{"path", "alias"},
             {"kind", "symlink"},
             {"target", "src/имя с пробелом\n.sh"},
             {"permissions", nullptr}}})}};
  const auto bytes = manifest.dump();
  Json begin{{"operationId", "device-project-one"},
             {"grantId", "native-read-transfer"},
             {"grantRevision", 1},
             {"resourceIdentity", "selected-device-root"},
             {"format", "file_tree"},
             {"manifestSha256", workspace_file_content_sha256(bytes)},
             {"manifestSize", bytes.size()}};
  rejects([&] { call("source_import_begin", begin); });
  const auto admitted = call("source_import_begin", begin, true);
  const auto imported = admitted.at("id");
  const Json selected{{"importId", imported}};
  expect(call("source_import_begin", begin, true) == admitted,
         "An import retry created another source");
  auto changed = begin;
  changed["resourceIdentity"] = "replaced-source";
  rejects([&] { call("source_import_begin", changed, true); });
  rejects([&] { call("source_import_state", selected, false, "bob"); });
  auto chunk = selected;
  chunk["offset"] = 0;
  chunk["contentBase64"] = encode_binary_base64(bytes);
  call("source_import_manifest_begin", selected);
  call("source_import_manifest_part", chunk);
  // Restart the actual authenticated owner transport before metadata commit.
  server.reset();
  server = std::make_unique<WorkspaceOwnerServer>(config);
  call("source_import_manifest_commit", selected);
  expect(call("source_import_manifest_begin", selected).at("applied") == true,
         "A lost manifest acknowledgement created a new transfer intent");
  const auto logical =
      std::filesystem::path("/client/projects/.maglev-device-imports") /
      workspace_file_content_sha256("alice") / imported.get<std::string>();
  rejects([&] {
    call("scope_prepare", {{"access", "observe"}}, false, "alice", logical);
  });
  auto file = selected;
  file["path"] = "src/имя с пробелом\n.sh";
  call("source_import_file_begin", file);
  const auto importer_key = workspace_file_content_sha256(
      Json::array({"alice", (scratch.root / "sources").string()}).dump());
  const auto uploads = config.tasks.private_state / "device-source-imports" /
                       importer_key / imported.get<std::string>() / "uploads";
  const auto part_name =
      workspace_file_content_sha256("src/имя с пробелом\n.sh") + ".part";
  TaskFile::write(uploads, part_name, content.substr(0, 5), {}, 0600);
  file["offset"] = 0;
  file["contentBase64"] = encode_binary_base64(content);
  call("source_import_file_part", file);
  call("source_import_file_part",
       file); // Exact chunk retry after a lost reply.
  call("source_import_file_commit", file);
  expect(call("source_import_file_begin", file).at("applied") == true,
         "A committed imported file was written again");
  const auto committed = call("source_import_commit", selected);
  expect(committed.at("status") == "committed" &&
             committed.at("logicalWorkspace") == logical.generic_string() &&
             committed.at("coverage").at("history") == "not_verified" &&
             !committed.at("coverage").at("posixModes").get<bool>(),
         "Import publication fabricated Git or provider metadata guarantees");
  expect(call("source_import_commit", selected) == committed,
         "A publication retry changed its retained source");
  const auto actual =
      scratch.root / "sources" / logical.lexically_relative("/client/projects");
  expect(
      TaskFile(actual, "src/имя с пробелом\n.sh", {}).read_bytes(1024) ==
              content &&
          TaskFile(actual, "src/имя с пробелом\n.sh", {}).mode() == 0755 &&
          std::filesystem::read_symlink(actual / "alias") ==
              "src/имя с пробелом\n.sh",
      "The owner import changed exact names, bytes, links or executable mode");
  expect(call("scope_prepare", {{"access", "observe"}}, false, "alice", logical)
             .contains("status"),
         "The committed import was not available to normal protected task "
         "creation");
  rejects([&] {
    call("scope_prepare", {{"access", "observe"}}, false, "bob", logical);
  });
  rejects([&] { call("source_import_file_begin", file); });
  // A source tree containing another principal's imports cannot copy them.
  const auto whole = call("scope_prepare", {{"access", "observe"}});
  expect(whole.contains("status"),
         "The reserved import folder broke ordinary sources");
}
void sandbox_checks(const char *service, const char *launcher) {
  Scratch scratch;
  auto config = scratch.Config();
  config.tasks.service_executable = service;
  config.tasks.sandbox_launcher = launcher;
  for (const auto *path :
       {"/usr/bin", "/usr/sbin", "/usr/include", "/usr/lib", "/usr/lib64",
        "/usr/libexec", "/usr/share", "/bin", "/sbin", "/lib", "/lib64",
        "/etc/ld.so.cache", "/etc/alternatives"})
    if (std::filesystem::exists(path))
      config.tasks.public_runtime.emplace_back(path);
  const auto source = scratch.root / "sources/first";
  TaskFile::write(source, "original.txt", "original\r\n", {});
  auto server = std::make_unique<WorkspaceOwnerServer>(config);
  WorkspaceOwnerClient client(config.endpoint, ::geteuid());
  auto call =
      [&](const std::string &operation, const Json &argument,
          const std::string &binding = std::string{}, bool approved = false,
          const std::filesystem::path &path = "/client/projects/first") {
        return client.Call("alice", path, operation, argument, binding,
                           approved, 5s);
      };
  const auto prepared = call("scope_prepare", {{"access", "change"}});
  expect(prepared.at("status") == "ok",
         "The host service did not prepare a task");
  const std::string creation = "mapped-task-operation-0001";
  const Json create{{"sourceId", prepared.at("sourceId")},
                    {"operationId", creation}};
  call("scope_create", create, "", true);
  Json state;
  const auto until = std::chrono::steady_clock::now() + 10s;
  do {
    state = call("scope_creation_state", {{"operationId", creation}});
    if (state.at("status") != "creating")
      break;
    expect(std::chrono::steady_clock::now() < until,
           "Mapped task creation timed out");
    std::this_thread::sleep_for(20ms);
  } while (true);
  expect(state.at("status") == "ok", state.dump().c_str());
  const std::string binding = state.at("taskBindingId");
  try {
    rejects([&] {
      call("scope_creation_state", {{"operationId", creation}}, "", false,
           "/client/projects/second");
    });
    const auto started =
        call("process_start",
             {{"operationId", "mapped-process-operation-0001"},
              {"taskId", creation},
              {"executable", "/bin/sh"},
              {"arguments",
               {"-c", "printf changed > /workspace/original.txt; read line; "
                      "printf '%s' \"$line\" > /workspace/continued.txt"}},
              {"directory", "."},
              {"terminal", true},
              {"rows", 24},
              {"columns", 80}},
             binding);
    const auto session = started.at("session").at("sessionId");
    expect(call("process_wait", {{"sessionId", session}, {"timeoutMs", 50}},
                binding)
               .at("waitTimedOut"),
           "The mapped PTY did not remain available for input");
    server.reset();
    server = std::make_unique<WorkspaceOwnerServer>(config);
    expect(
        call("process_list", Json::object(), binding).at("sessions").size() ==
            1,
        "Proxy restart duplicated or lost the live process");
    call("process_terminal_ordered_input",
         {{"sessionId", session},
          {"sequence", 1},
          {"input", {{"type", "paste"}, {"codepoints", {111, 107, 10}}}},
          {"timeoutMs", 1000}},
         binding);
    expect(call("process_wait", {{"sessionId", session}, {"timeoutMs", 2000}},
                binding)
                   .at("session")
                   .at("exitCode") == 0,
           "The mapped PTY did not complete after service restart");
    expect(TaskFile(source, "original.txt", {}).read_bytes(64) ==
               "original\r\n",
           "The mapped task changed the original before review");
    expect(call("file_read", {{"path", "continued.txt"}}, binding)
                   .at("file")
                   .at("contentBase64") == "b2s=",
           "The mapped file owner lost terminal output");
    const auto preview =
        call("scope_file_preview", {{"path", "original.txt"}}, binding);
    const auto review = preview.at("applyReview").at("reviewId");
    rejects([&] { call("scope_file_apply", {{"reviewId", review}}, binding); });
    expect(call("scope_file_apply", {{"reviewId", review}}, binding, true)
                   .at("effect") == "applied",
           "Explicit reviewed application failed through the proxy");
    TaskFile::write(source, "original.txt", "later user edit\r\n", {});
    expect(call("scope_file_apply_state", {{"reviewId", review}}, binding)
                       .at("effect") == "applied" &&
               TaskFile(source, "original.txt", {}).read_bytes(64) ==
                   "later user edit\r\n",
           "Lost acknowledgement recovery replayed an original-source write");
  } catch (...) {
    call("scope_release", Json::object(), binding);
    throw;
  }
  call("scope_release", Json::object(), binding);
}
} // namespace
int main(int argc, char **argv) {
  try {
    boundary_checks();
    device_import_checks();
    if (argc == 3)
      sandbox_checks(argv[1], argv[2]);
    else
      expect(argc == 1, "Supply the native owner and sandbox launcher");
    std::cout << "Workspace owner mapping, authority, exact payload and "
                 "restart: PASS\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
