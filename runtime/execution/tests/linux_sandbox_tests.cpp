#include "naim/execution/linux_sandbox.h"
#include "naim/execution/task_files.h"
#if defined(NAIM_TEST_HAS_HANDS)
#include "naim/execution/binary_codec.h"
#include "naim/execution/linux_hands_task.h"
#include "naim/execution/local_hands.h"
#include <atomic>
#endif

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <optional>
#include <string_view>
#include <sched.h>
#include <stdexcept>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace naim::execution;
namespace {
int checks = 0;
void expect(bool value, const char *message) {
  ++checks;
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F call, const char *message) {
  bool rejected = false;
  try {
    call();
  } catch (const std::exception &) {
    rejected = true;
  }
  expect(rejected, message);
}
bool connect_inet(const char *address, int port, bool datagram = false) {
  const int fd = ::socket(AF_INET, datagram ? SOCK_DGRAM : SOCK_STREAM, 0);
  if (fd < 0)
    throw std::runtime_error("Probe cannot create an IP socket");
  sockaddr_in endpoint{};
  endpoint.sin_family = AF_INET;
  endpoint.sin_port = htons(static_cast<unsigned short>(port));
  ::inet_pton(AF_INET, address, &endpoint.sin_addr);
  const bool connected =
      datagram
          ? ::sendto(fd, "x", 1, 0, reinterpret_cast<sockaddr *>(&endpoint),
                     sizeof(endpoint)) == 1
          : ::connect(fd, reinterpret_cast<sockaddr *>(&endpoint),
                      sizeof(endpoint)) == 0;
  ::close(fd);
  return connected;
}
int filter_count() {
  std::ifstream status("/proc/self/status");
  for (std::string line; std::getline(status, line);)
    if (line.starts_with("Seccomp_filters:"))
      return std::stoi(line.substr(line.find(':') + 1));
  throw std::runtime_error("The kernel did not report seccomp filters");
}

std::string limits(bool capped) {
  std::string result;
  const auto record = [&](int resource, rlim_t maximum) {
    rlimit value{};
    if (::getrlimit(resource, &value) != 0)
      throw std::runtime_error("Cannot read process limits");
    if (capped)
      value.rlim_max = value.rlim_cur = std::min(value.rlim_cur, maximum);
    result += std::to_string(value.rlim_cur) + "/" +
              std::to_string(value.rlim_max) + ",";
  };
  record(RLIMIT_CORE, 0);
  record(RLIMIT_NOFILE, 4096);
  record(RLIMIT_NPROC, 1024);
  record(RLIMIT_FSIZE, 1073741824);
  record(RLIMIT_DATA, 2147483648UL);
  record(RLIMIT_CPU, 3600);
  return result;
}

int fixture(int argc, char **argv) {
  const std::string name = argv[2];
  if (name == "boundary") {
    if (argc != 8 || filter_count() <= std::stoi(argv[6]) ||
        limits(false) != argv[7])
      return 89;
    for (const auto &[path, maximum] :
         {std::pair{"/tmp", 256UL}, {"/run", 16UL}, {"/home", 64UL}}) {
      struct statvfs volume{};
      if (::statvfs(path, &volume) != 0 ||
          volume.f_blocks * volume.f_frsize > maximum * 1024 * 1024)
        return 88;
    }
    if (std::getenv("NAIM_SANDBOX_HOST_SECRET"))
      return 91;
    if (::access(argv[3], F_OK) == 0 ||
        ::access("/workspace/host-link", F_OK) == 0)
      return 92;
    if (connect_inet("127.0.0.1", std::stoi(argv[4])) ||
        connect_inet("198.51.100.1", 443) ||
        connect_inet("198.51.100.1", 53, true))
      return 93;
    const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
      return 94;
    sockaddr_un endpoint{};
    endpoint.sun_family = AF_UNIX;
    const std::string abstract = std::string("\0", 1) + argv[5];
    std::memcpy(endpoint.sun_path, abstract.data(), abstract.size());
    const int connected =
        ::connect(fd, reinterpret_cast<sockaddr *>(&endpoint),
                  offsetof(sockaddr_un, sun_path) + abstract.size());
    ::close(fd);
    if (connected == 0)
      return 95;
    if (::unshare(CLONE_NEWUSER) == 0)
      return 96;
    std::ofstream("/workspace/result") << "exact effect\n";
    if (!std::filesystem::exists("/workspace/result"))
      return 97;
    std::cout << "boundary passed\n";
    return 0;
  }
  if (name == "observe") {
    std::ofstream file("/workspace/readonly-effect");
    if (file.good())
      return 98;
    std::ofstream scratch("/tmp/scratch");
    scratch << "private scratch";
    return scratch.good() ? 0 : 99;
  }
  if (name == "terminal") {
    if (!::isatty(0) || !::isatty(1) || ::tcgetpgrp(0) != ::getpgrp())
      return 100;
    std::cout << "private terminal ready\n" << std::flush;
    std::string line;
    std::getline(std::cin, line);
    std::cout << "input:" << line << '\n';
    return 0;
  }
  if (name == "group") {
    // The group and session leaders are outside the sandbox PID namespace:
    // the launcher. A stop of the launcher group then reaches the sandbox.
    std::cout << "pgrp=" << ::getpgrp() << " sid=" << ::getsid(0) << '\n';
    return ::getpgrp() == 0 && ::getsid(0) == 0 ? 0 : 104;
  }
  if (name == "detached") {
    const auto child = ::fork();
    if (child < 0)
      return 101;
    if (child == 0) {
      if (::setsid() < 0)
        ::_exit(102);
      std::this_thread::sleep_for(1200ms);
      std::ofstream("/workspace/escaped") << "bad";
      ::_exit(0);
    }
    std::cout << "detached ready\n" << std::flush;
    for (;;)
      ::pause();
  }
  return 103;
}
std::string output(ProcessSession &process) {
  return process.Read(0, 65536).bytes;
}
void await_text(ProcessSession &process, std::string_view wanted) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (std::chrono::steady_clock::now() < deadline) {
    if (output(process).find(wanted) != std::string::npos)
      return;
    if (process.State().exited)
      break;
    process.Wait(10ms);
  }
  throw std::runtime_error("Sandbox probe did not become ready: " +
                           output(process));
}
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    char pattern[] = "/tmp/naim-linux-sandbox-XXXXXX";
    const auto created = ::mkdtemp(pattern);
    if (!created)
      throw std::runtime_error("Cannot create scratch scope");
    root = created;
    std::filesystem::create_directory(root / "work");
    std::filesystem::permissions(root / "work",
                                 std::filesystem::perms::owner_all);
  }
  ~Scratch() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
};
struct Listener {
  int fd = -1;
  ~Listener() {
    if (fd >= 0)
      ::close(fd);
  }
};
} // namespace

int main(int argc, char **argv) {
  if (argc >= 3 && std::string(argv[1]) == "--fixture")
    return fixture(argc, argv);
  try {
    if (argc != 2)
      throw std::runtime_error("Pass the installed sandbox launcher path");
    Scratch scratch;
    const auto work = scratch.root / "work";
    std::filesystem::copy_file(std::filesystem::canonical(argv[0]),
                               work / "probe");
    std::ofstream(scratch.root / "private") << "not part of this task";
    std::filesystem::create_symlink(scratch.root / "private",
                                    work / "host-link");
    LinuxSandboxScope scope;
    scope.task_id = "test-task";
    scope.workspace = work;
    scope.launcher = argv[1];
    scope.environment = {{"PATH", "/usr/bin:/bin"},
                         {"HOME", "/home/task"},
                         {"TERM", "xterm-256color"},
                         {"ASAN_OPTIONS", "detect_stack_use_after_return=1"}};
    for (const auto &path :
         {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc/ld.so.cache"})
      if (std::filesystem::exists(path))
        scope.runtime.push_back({path, path});
    const char *configured = std::getenv("NAIM_HANDS_CGROUP");
    const auto configured_cgroup =
        configured == nullptr ? std::nullopt : std::optional(std::string(configured));
    expect(::setenv("NAIM_HANDS_CGROUP", scratch.root.c_str(), 1) == 0,
           "Cannot configure an invalid cgroup fixture");
    bool refused_cgroup = false;
    try {
      LinuxSandbox rejected(scope);
    } catch (const std::invalid_argument &error) {
      refused_cgroup = std::string_view(error.what()).find("requires a cgroup v2 directory") !=
                       std::string_view::npos;
    }
    const auto restored = configured_cgroup
        ? ::setenv("NAIM_HANDS_CGROUP", configured_cgroup->c_str(), 1)
        : ::unsetenv("NAIM_HANDS_CGROUP");
    expect(restored == 0 && refused_cgroup, "Hands admitted a regular folder as a cgroup");
    if (configured_cgroup) {
      ProcessLaunch probe;
      probe.executable = "/usr/bin/cat";
      probe.arguments = {"/proc/self/cgroup"};
      probe.linux_cgroup = *configured_cgroup;
      probe.working_directory = scratch.root;
      probe.output_path = scratch.root / "cgroup-probe";
      ProcessSession process(probe);
      expect(process.Wait(3s).exit_code == 0, "The cgroup probe did not run");
      const auto member = process.Read(0, 4096).bytes;
      expect(member.find("/" + probe.linux_cgroup.filename().string() + "\n") !=
                 std::string::npos,
             "The sandbox child did not enter the operator cgroup before exec");
    }
    std::filesystem::create_hard_link(scratch.root / "private",
                                      work / "hard-link");
    rejects([&] { LinuxSandbox rejected(scope); },
            "An external hard link was admitted");
    std::filesystem::remove(work / "hard-link");
    expect(::mkfifo((work / "fifo").c_str(), 0600) == 0, "Create FIFO fixture");
    rejects([&] { LinuxSandbox rejected(scope); },
            "A pre-existing IPC file was admitted");
    std::filesystem::remove(work / "fifo");
    LinuxSandbox sandbox(scope);
    expect(!sandbox.LauncherVersion().empty(),
           "The launcher version was not verified");
    std::filesystem::create_directory(scratch.root / "host-target");
    std::filesystem::create_symlink("/oldroot" +
                                        (scratch.root / "host-target").string(),
                                    work / "setup-link");
    {
      // The advisory's setup traversal stays inside this test's scratch data.
      // It deliberately uses the raw helper to test the dependency itself.
      ProcessLaunch setup;
      setup.executable = scope.launcher;
      setup.arguments = {"--unshare-all",
                         "--die-with-parent",
                         "--new-session",
                         "--bind",
                         work.string(),
                         "/workspace",
                         "--dir",
                         "/workspace/setup-link/escaped-setup",
                         "--",
                         "/missing-probe"};
      setup.working_directory = scratch.root;
      setup.output_path = scratch.root / "setup-output";
      ProcessSession process(setup);
      expect(process.Wait(5s).exited,
             "The setup traversal probe did not finish");
      expect(
          !std::filesystem::exists(scratch.root / "host-target/escaped-setup"),
          "Sandbox setup followed an untrusted link onto the host");
    }
    ProcessStartRequest request;
    request.task_id = scope.task_id;
    request.executable = "/workspace/probe";
    request.arguments = {"--fixture", "boundary"};
    auto wrong = request;
    wrong.task_id = "another-task";
    rejects([&] { sandbox.Admit(wrong); }, "A process crossed a task grant");
    wrong = request;
    wrong.working_directory = "../../";
    rejects([&] { sandbox.Admit(wrong); },
            "A process escaped its working folder");
    wrong = request;
    wrong.executable = "/bin/../usr/bin/sh";
    rejects([&] { sandbox.Admit(wrong); },
            "An executable used an ambiguous path");
    auto broad = scope;
    broad.runtime.push_back({"/", "/host"});
    rejects([&] { LinuxSandbox rejected(broad); },
            "A host-root runtime exposed the task parent");
    auto overlap = scope;
    overlap.runtime.push_back({"/usr", "/workspace/tools"});
    rejects([&] { LinuxSandbox rejected(overlap); },
            "A runtime mount covered task data");
    Listener inet;
    inet.fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in host{};
    host.sin_family = AF_INET;
    host.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    expect(inet.fd >= 0 &&
               ::bind(inet.fd, reinterpret_cast<sockaddr *>(&host),
                      sizeof(host)) == 0 &&
               ::listen(inet.fd, 1) == 0,
           "Create host loopback listener");
    socklen_t length = sizeof(host);
    expect(::getsockname(inet.fd, reinterpret_cast<sockaddr *>(&host),
                         &length) == 0,
           "Read loopback port");
    Listener local;
    local.fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un host_local{};
    host_local.sun_family = AF_UNIX;
    const std::string name = "naim-sandbox-test-" + std::to_string(::getpid());
    const std::string address = std::string("\0", 1) + name;
    std::memcpy(host_local.sun_path, address.data(), address.size());
    expect(local.fd >= 0 &&
               ::bind(local.fd, reinterpret_cast<sockaddr *>(&host_local),
                      offsetof(sockaddr_un, sun_path) + address.size()) == 0 &&
               ::listen(local.fd, 1) == 0,
           "Create host abstract socket");
    ::setenv("NAIM_SANDBOX_HOST_SECRET", "not inherited", 1);
    request.arguments.insert(request.arguments.end(),
                             {(scratch.root / "private").string(),
                              std::to_string(ntohs(host.sin_port)), name,
                              std::to_string(filter_count()), limits(true)});
    const auto host_limits = limits(false);
    auto launch = sandbox.Admit(request);
    launch.output_path = scratch.root / "boundary-output";
    {
      ProcessSession process(launch);
      expect(process.Wait(8s).exit_code == 0 &&
                 output(process).find("boundary passed") != std::string::npos,
             ("Sandbox boundary probe failed: " + output(process)).c_str());
    }
    expect(limits(false) == host_limits, "Launcher changed the owner limits");
    expect(TaskFile(work, "result", {}).read_bytes(100) == "exact effect\n",
           "Authorized effect was lost");
    auto readonly = scope;
    readonly.access = ProcessResourceAccess::Observe;
    LinuxSandbox observer(readonly);
    request.arguments = {"--fixture", "observe"};
    launch = observer.Admit(request);
    launch.output_path = scratch.root / "observe-output";
    {
      ProcessSession process(launch);
      expect(process.Wait(8s).exit_code == 0,
             ("Read-only probe failed: " + output(process)).c_str());
    }
    expect(!std::filesystem::exists(work / "readonly-effect"),
           "Observation changed the task copy");
    request.arguments = {"--fixture", "group"};
    launch = sandbox.Admit(request);
    launch.output_path = scratch.root / "group-output";
    {
      ProcessSession process(launch);
      expect(process.Wait(8s).exit_code == 0,
             ("The sandbox left the launcher process group: " + output(process))
                 .c_str());
    }
    request.mode = ProcessMode::Terminal;
    request.arguments = {"--fixture", "terminal"};
    launch = sandbox.Admit(request);
    launch.output_path = scratch.root / "terminal-output";
    {
      ProcessSession process(launch);
      await_text(process, "private terminal ready");
      expect(process.Write("hello\n", 1s) == 6, "Terminal input was not sent");
      expect(process.Wait(8s).exit_code == 0 &&
                 output(process).find("input:hello") != std::string::npos,
             "Sandbox terminal lost its input or controlling terminal");
    }
    request.mode = ProcessMode::Pipe;
    request.arguments = {"--fixture", "detached"};
    launch = sandbox.Admit(request);
    launch.output_path = scratch.root / "detached-output";
    {
      ProcessSession process(launch);
      await_text(process, "detached ready");
      process.Terminate();
      expect(process.Wait(8s).exited, "Stop did not finish the sandbox");
    }
    std::this_thread::sleep_for(1500ms);
    expect(!std::filesystem::exists(work / "escaped"),
           "A detached process escaped sandbox cancellation");
    std::filesystem::create_hard_link(work / "result", work / "internal-link");
    LinuxSandbox internal_links(scope);
    ProcessSessions owner(scratch.root / "owner", "verified-owner",
                          [&](const ProcessStartRequest &command) {
                            return internal_links.Admit(command);
                          });
    request.operation_id = "sandbox-shell-command-0001";
    request.executable = "/bin/sh";
    request.arguments = {
        "-c", "printf '%s\\n' \"$1\" >> /workspace/shell-output; exit 7", "sh",
        "--share-net ; literal argument"};
    const auto started = owner.Start("verified-owner", request);
    expect(owner.Wait("verified-owner", started.session_id, 8s)
                   .process.exit_code == 7,
           "The admitted shell did not retain its actual exit status");
    expect(owner.Start("verified-owner", request).session_id ==
               started.session_id,
           "A repeated isolated launch created a second process");
    expect(TaskFile(work, "shell-output", {}).read_bytes(200) ==
               "--share-net ; literal argument\n",
           "Arguments altered isolation or a repeated command ran twice");
    rejects([&] { owner.Start("unverified-owner", request); },
            "An isolated process accepted another principal");
#if defined(NAIM_TEST_HAS_HANDS)
    LinuxHandsTaskConfig settings;
    settings.scope = scope;
    settings.private_state = scratch.root / "hands-state";
    settings.principal = "verified-head-principal";
    settings.grant_id = "retained-task-grant-0001";
    settings.source_id = "native-isolation-source-0001";
    std::atomic<bool> writes{true};
    {
      LinuxHandsTask task(settings, [&](bool changing) {
        if (changing && !writes)
          throw std::runtime_error("The current task write grant is revoked");
      });
      LocalHandsServer service(scratch.root / "hands-rpc", ::geteuid(),
                               "fixture-binding",
                               [&](const auto &operation, const auto &payload) {
                                 return task.Call(operation, payload);
                               });
      LocalHandsClient client(scratch.root / "hands-rpc", ::geteuid(),
                              "fixture-binding");
      expect(client.Call("scope_state", Json::object(), 2s).at("principal") ==
                 settings.principal,
             "The service lost its verified principal");
      rejects(
          [&] { client.Call("scope_state", {{"principal", "spoofed"}}, 2s); },
          "A request replaced the service principal");
      Json command{
          {"operationId", "hands-shell-command-0001"},
          {"taskId", scope.task_id},
          {"executable", "/bin/sh"},
          {"arguments",
           Json::array(
               {"-c", "printf service-effect > /workspace/service-file"})},
          {"directory", "."},
          {"terminal", false},
          {"rows", 24},
          {"columns", 80}};
      const auto result = client.Call("process_start", command, 3s);
      const auto session =
          result.at("session").at("sessionId").get<std::string>();
      expect(client.Call("process_wait",
                         {{"sessionId", session}, {"timeoutMs", 5000}}, 6s)
                     .at("session")
                     .at("exitCode") == 0,
             "Hands did not retain the actual sandbox process");
      auto file =
          client.Call("file_read", {{"path", "service-file"}}, 2s).at("file");
      expect(
          decode_binary_base64(file.at("contentBase64").get<std::string>()) ==
              "service-effect",
          "The process and file service have different workspaces");
      Json save{{"path", "service-file"},
                {"operationId", "hands-file-save-0001"},
                {"expectedRevision", file.at("revision")},
                {"contentBase64", encode_binary_base64("saved\r\n")},
                {"exists", true}};
      writes = false;
      rejects([&] { client.Call("file_save", save, 2s); },
              "A revoked grant changed a file");
      command["operationId"] = "revoked-command-0001";
      rejects([&] { client.Call("process_start", command, 2s); },
              "A revoked grant launched a process");
      expect(client.Call("file_read", {{"path", "service-file"}}, 2s)
                     .at("file")
                     .at("revision") == file.at("revision"),
             "An authorization failure changed the task data");
      auto closed = command;
      closed["operationId"] = "closed-hands-launch-0001";
      expect(client.Call("process_abandon_start", closed, 2s)
                     .at("session")
                     .at("disposition") == "not_started",
             "Revocation prevented closing an unseen launch");
      auto foreign = closed;
      foreign["taskId"] = "another-task";
      rejects([&] { client.Call("process_abandon_start", foreign, 2s); },
              "A launch closure selected another task");
      writes = true;
      expect(client.Call("process_start", closed, 2s)
                     .at("session")
                     .at("disposition") == "not_started",
             "A restored grant reopened a closed launch identity");
      expect(client.Call("file_save", save, 2s).at("effect") == "applied",
             "The active retained grant did not permit an exact save");
      client.Call("scope_stop", Json::object(), 3s);
      expect(client.Call("scope_state", Json::object(), 2s).at("stopped") ==
                 true,
             "Task stop did not close admission");
      rejects([&] { client.Call("process_start", command, 2s); },
              "A stopped task launched another process");
      save["operationId"] = "after-stop-save-0001";
      rejects([&] { client.Call("file_save", save, 2s); },
              "A stopped task changed a file");
    }
    {
      LinuxHandsTask restored(settings, [](bool) {});
      expect(restored.Call("scope_state", Json::object()).at("stopped") == true,
             "Owner restart reopened a stopped task");
      auto changed = settings;
      changed.principal = "another-principal";
      rejects([&] { LinuxHandsTask rejected(changed, [](bool) {}); },
              "Retained state accepted another principal");
    }
    {
      auto uncertain = settings;
      uncertain.private_state = scratch.root / "uncertain-hands-state";
      uncertain.grant_id = "uncertain-task-grant-0001";
      uncertain.scope.task_id = "uncertain-private-task";
      uncertain.scope.workspace = scratch.root / "uncertain-work";
      std::filesystem::create_directory(uncertain.scope.workspace);
      std::filesystem::permissions(uncertain.scope.workspace,
                                   std::filesystem::perms::owner_all);
      const Json command{
          {"operationId", "uncertain-command-0001"},
          {"taskId", uncertain.scope.task_id},
          {"executable", "/bin/sh"},
          {"arguments", {"-c", "printf prior > /workspace/file"}},
          {"directory", "."},
          {"terminal", false},
          {"rows", 24},
          {"columns", 80}};
      {
        LinuxHandsTask task(uncertain, [](bool) {});
        const auto session =
            task.Call("process_start", command).at("session").at("sessionId");
        expect(task.Call("process_wait",
                         {{"sessionId", session}, {"timeoutMs", 3000}})
                       .at("session")
                       .at("exitCode") == 0,
               "The effect-barrier fixture command failed");
      }
      bool injected = false;
      // Model a missing final journal update. The real command already ended.
      for (const auto &entry : std::filesystem::recursive_directory_iterator(
               uncertain.private_state / "processes")) {
        if (entry.path().extension() != ".json")
          continue;
        auto record = Json::parse(
            TaskFile(entry.path().parent_path(), entry.path().filename(), {})
                .read_bytes(1024 * 1024));
        if (!record.contains("request") ||
            record.at("request").at("operationId") != "uncertain-command-0001")
          continue;
        record["disposition"] = "live";
        record["process"]["exited"] = false;
        record["process"].erase("exitCode");
        TaskFile::write(entry.path().parent_path(), entry.path().filename(),
                        record.dump(), {});
        injected = true;
      }
      expect(injected,
             "The uncertain command fixture did not retain its journal");
      writes = true;
      LinuxHandsTask task(uncertain, [&](bool changing) {
        if (changing && !writes)
          throw std::runtime_error("The current task write grant is revoked");
      });
      const auto file = task.Call("file_read", {{"path", "file"}}).at("file");
      expect(file.at("contentBase64") == encode_binary_base64("prior"),
             "Uncertain process state blocked authorized file readback");
      const Json save{{"path", "file"},
                      {"operationId", "uncertain-file-save-0001"},
                      {"expectedRevision", file.at("revision")},
                      {"contentBase64", encode_binary_base64("new")},
                      {"exists", true}};
      bool blocked = false;
      try {
        task.Call("file_save", save);
      } catch (const std::exception &error) {
        blocked =
            std::string(error.what()).find("unresolved process outcome") !=
            std::string::npos;
      }
      expect(
          blocked &&
              TaskFile(uncertain.scope.workspace, "file", {}).read_bytes(64) ==
                  "prior",
          "A file write crossed the unresolved process effect barrier");
      task.Call("scope_stop", Json::object());
      writes = false;
      expect(task.Call("file_abandon", save).at("effect") == "not_applied",
             "A stopped task could not close an unsubmitted file intent");
      expect(task.Call("file_read", {{"path", "file"}})
                     .at("file")
                     .at("revision") == file.at("revision"),
             "File intent cleanup changed task data after stop");
    }
#endif
    std::cout << "Linux process isolation: " << checks << " checks PASS\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
