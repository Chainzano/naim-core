#include "naim/execution/process_protocol.h"
#include "naim/execution/process_sessions.h"
#include "naim/execution/task_files.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <future>
#include <iostream>
#include <random>
#include <stdexcept>
#include <termios.h>
#include <thread>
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
template <class F> void rejects(F run, const char *message) {
  bool rejected = false;
  try {
    run();
  } catch (const std::exception &) {
    rejected = true;
  }
  expect(rejected, message);
}
ProcessStartRequest request(const std::filesystem::path &executable,
                            const std::string &operation,
                            const std::string &fixture,
                            ProcessMode mode = ProcessMode::Pipe) {
  ProcessStartRequest result;
  result.operation_id = operation;
  result.task_id = "authorized-test-task";
  result.executable = executable;
  result.arguments = {fixture};
  result.mode = mode;
  result.rows = 8;
  result.columns = 40;
  return result;
}
ProcessSessions::Admission admission(const std::filesystem::path &root,
                                     const std::filesystem::path &fixture) {
  // Trusted scratch fixtures only. This admission adapter is deliberately
  // not a production process sandbox or a model-facing executor.
  return [root, fixture](const ProcessStartRequest &request) {
    if (request.task_id != "authorized-test-task" ||
        request.executable != fixture)
      throw std::runtime_error("Test authority denied");
    ProcessLaunch launch;
    launch.executable = request.executable;
    launch.arguments = request.arguments;
    launch.working_directory = root;
    return launch;
  };
}
std::string file_bytes(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input),
          std::istreambuf_iterator<char>()};
}
std::u32string line(const TerminalFrame &frame, int row) {
  std::u32string value;
  for (int column = 0; column < frame.columns; ++column) {
    const auto &text =
        frame.cells.at(std::size_t(row) * frame.columns + column).text;
    value += text.empty() ? U" " : text;
  }
  return value;
}
void wait_output(ProcessSessions &owner, const std::string &id,
                 std::string_view text) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (std::chrono::steady_clock::now() < deadline) {
    const auto output = owner.Read("alice", id, 0, 16384);
    if (output.bytes.find(text) != std::string::npos)
      return;
    std::this_thread::sleep_for(5ms);
  }
  throw std::runtime_error("Fixture did not produce expected output");
}
int fixture(const std::string &name) {
  if (name == "--no-read") {
    std::cout << "not-reading" << std::flush;
    std::this_thread::sleep_for(20s);
    return 0;
  }
  if (name == "--echo") {
    std::cout << "ready\n" << std::flush;
    std::string first, second;
    std::getline(std::cin, first);
    std::getline(std::cin, second);
    std::cout << "first:" << first << ";second:" << second << '\n'
              << std::flush;
    return 7;
  }
  if (name == "--ordered") {
    std::cout << "ordered-ready" << std::flush;
    std::string input;
    std::getline(std::cin, input);
    std::cout << "received:" << input << ":end" << std::flush;
    return 0;
  }
  if (name == "--oneshot") {
    std::ofstream("effects", std::ios::app) << 'x';
    std::cout << "one effect\n" << std::flush;
    return 9;
  }
  if (name == "--terminal") {
    std::cout << "\033[?1049h\033[2J\033[Hanchor";
    for (int i = 0; i < 10000; ++i)
      std::cout << "\033[2;1Hprogress";
    // Output is a stream: seeing ready must also prove the Unicode suffix
    // before it has been parsed. A PTY read can split this flush anywhere.
    std::cout << "\033[6;1HПривет é 界"
                 "\033[7;1H\033[1;3;4;8;9;38;2;120;190;255mZ\033[0m"
                 "\033[3;1Hready"
              << std::flush;
    std::string text;
    std::getline(std::cin, text);
    std::cout << "\033[4;1Hreceived:" << text << std::flush;
    return 11;
  }
  if (name == "--query") {
    termios settings{};
    if (::tcgetattr(STDIN_FILENO, &settings) < 0)
      return 91;
    settings.c_lflag &= ~(ICANON | ECHO);
    settings.c_cc[VMIN] = 1;
    settings.c_cc[VTIME] = 0;
    if (::tcsetattr(STDIN_FILENO, TCSANOW, &settings) < 0)
      return 92;
    std::cout << "\033[6n" << std::flush;
    std::string reply(6, '\0');
    std::size_t offset = 0;
    while (offset < reply.size()) {
      const auto count =
          ::read(STDIN_FILENO, reply.data() + offset, reply.size() - offset);
      if (count <= 0)
        return 93;
      offset += static_cast<std::size_t>(count);
    }
    return reply == "\033[1;1R" ? 33 : 94;
  }
  if (name == "--wait") {
    std::cout << "waiting\n" << std::flush;
    std::string input;
    std::getline(std::cin, input);
    return 0;
  }
  if (name == "--observer") {
    std::cout << "first\n" << std::flush;
    std::this_thread::sleep_for(30ms);
    std::cout << "second\n" << std::flush;
    return 17;
  }
  if (name == "--delayed-effect") {
    std::cout << "ready\n" << std::flush;
    std::this_thread::sleep_for(150ms);
    std::ofstream("crash-effects", std::ios::app) << 'x';
    return 0;
  }
  return 99;
}
void scope_stop_checks(const std::filesystem::path &root,
                       const std::filesystem::path &executable) {
  const std::string scope_a = "activation-scope-a-01",
                    scope_b = "activation-scope-b-01";
  auto first = request(executable, "scope-launch-a-0001", "--no-read");
  auto second = request(executable, "scope-launch-b-0001", "--echo");
  first.owner_scope = scope_a;
  second.owner_scope = scope_b;
  unsigned admitted = 0;
  const auto admit = admission(root, executable);
  const auto counted = [&](const ProcessStartRequest &value) {
    ++admitted;
    return admit(value);
  };
  {
    ProcessSessions owner(root / "scope-owners", "alice", counted);
    ProcessProtocol protocol(owner);
    const auto a = owner.Start("alice", first),
               b = owner.Start("alice", second);
    wait_output(owner, a.session_id, "not-reading");
    wait_output(owner, b.session_id, "ready");
    expect(a.owner_scope == scope_a && b.owner_scope == scope_b,
           "Process state lost its Head owner attribution");
    rejects([&] { owner.StopScope("bob", scope_a); },
            "A different principal stopped an owner scope");
    rejects([&] { owner.StopScope("alice", ""); },
            "Empty owner scope became a task-wide stop");
    const auto stopped =
        protocol.Call("alice", "process_stop_scope", {{"ownerScope", scope_a}});
    expect(stopped.at("status") == "ok" &&
               stopped.at("revocationRetained") == true &&
               stopped.at("sessions").size() == 1 &&
               stopped.at("sessions").at(0).at("ownerScope") == scope_a &&
               owner.State("alice", b.session_id).disposition ==
                   ProcessDisposition::Live,
           "Stopping one conversation stopped another conversation's process");
    const auto refused_input =
        owner.Write("alice", a.session_id, "scope-closed-input-0001",
                    "must not arrive\n", 100ms);
    expect(refused_input.finished && refused_input.bytes_written == 0 &&
               !refused_input.error.empty(),
           "A stopped scope accepted new process input or lost its "
           "non-delivery receipt");
    expect(owner.Wait("alice", a.session_id, 5s).process.exited,
           "Scope stop did not terminate its attached process");
    auto late = first;
    late.operation_id = "scope-late-launch-a-0001";
    const auto before = admitted;
    expect(owner.Start("alice", late).disposition ==
                   ProcessDisposition::NotStarted &&
               admitted == before,
           "A fresh launch identity escaped the closed owner scope");
    const std::string input = "one\ntwo\n";
    const auto written =
        owner.Write("alice", b.session_id, "scope-input-b-0001", input, 500ms);
    expect(written.finished && written.bytes_written == input.size() &&
               owner.Wait("alice", b.session_id, 5s).process.exit_code == 7,
           "A sibling process could not continue after another scope stopped");
    const auto again = owner.StopScope("alice", scope_a);
    expect(again.revocation_retained && again.unresolved_sessions.empty(),
           "Repeated scope stop failed on a completed process");
    const auto unused = owner.StopScope("alice", "unused-owner-scope-01");
    expect(unused.revocation_retained && unused.sessions.empty(),
           "An unseen scope could not close before a delayed start");
  }
  {
    ProcessSessions owner(root / "scope-owners", "alice", counted);
    auto late = first;
    late.operation_id = "scope-restart-launch-a-0001";
    const auto before = admitted;
    expect(owner.Start("alice", late).disposition ==
                   ProcessDisposition::NotStarted &&
               admitted == before,
           "Restart discarded owner-scope launch revocation");
    late.owner_scope = "unused-owner-scope-01";
    late.operation_id = "scope-unused-launch-0001";
    expect(owner.Start("alice", late).disposition ==
                   ProcessDisposition::NotStarted &&
               admitted == before,
           "An unseen launch bypassed a retained scope closure after restart");
    late.owner_scope = "activation-scope-a-02";
    late.operation_id = "scope-new-activation-0001";
    const auto fresh = owner.Start("alice", late);
    expect(fresh.disposition == ProcessDisposition::Live &&
               admitted == before + 1,
           "A distinct authorized activation inherited an old cancellation");
    owner.StopScope("alice", late.owner_scope);
    owner.Wait("alice", fresh.session_id, 5s);
  }
  {
    ProcessSessions owner(root / "scope-diagnostics", "alice", counted);
    auto a_request = first, b_request = first;
    a_request.owner_scope = b_request.owner_scope = "diagnostic-owner-scope";
    a_request.operation_id = "diagnostic-launch-a-0001";
    b_request.operation_id = "diagnostic-launch-b-0001";
    const auto a = owner.Start("alice", a_request),
               b = owner.Start("alice", b_request);
    wait_output(owner, a.session_id, "not-reading");
    wait_output(owner, b.session_id, "not-reading");
    const auto journal = root / "scope-diagnostics" / (a.session_id + ".json");
    const auto backup = root / "scope-diagnostics" / (a.session_id + ".saved");
    std::filesystem::rename(journal, backup);
    std::filesystem::create_directory(journal);
    const auto stopped = owner.StopScope("alice", a_request.owner_scope);
    expect(stopped.revocation_retained &&
               std::find(stopped.unresolved_sessions.begin(),
                         stopped.unresolved_sessions.end(),
                         a.session_id) != stopped.unresolved_sessions.end() &&
               owner.Wait("alice", b.session_id, 5s).process.exited,
           "One failed journal prevented a sibling stop or became false "
           "completion");
    std::filesystem::remove(journal);
    std::filesystem::rename(backup, journal);
    owner.Wait("alice", a.session_id, 5s);
    expect(owner.StopScope("alice", a_request.owner_scope)
               .unresolved_sessions.empty(),
           "Restored diagnostics could not confirm an already stopped scope");
  }
  {
    const auto directory = root / "scope-marker-failure";
    const auto moved = root / "scope-marker-displaced";
    ProcessSessions owner(directory, "alice", counted);
    std::filesystem::rename(directory, moved);
    const std::string scope = "scope-marker-retry-01";
    expect(!owner.StopScope("alice", scope).revocation_retained &&
               !owner.StopScope("alice", scope).revocation_retained,
           "A repeated failed closure became a false durable acknowledgement");
    std::filesystem::rename(moved, directory);
    expect(owner.StopScope("alice", scope).revocation_retained,
           "A failed scope closure could not retry after storage recovery");
    auto delayed = first;
    delayed.owner_scope = scope;
    delayed.operation_id = "scope-marker-delayed-01";
    const auto before = admitted;
    expect(owner.Start("alice", delayed).disposition ==
                   ProcessDisposition::NotStarted &&
               admitted == before,
           "A delayed start escaped a recovered scope closure");
  }
  {
    ProcessSessionLimits limits;
    limits.records = 1;
    ProcessSessions owner(root / "scope-limit", "alice", counted, limits);
    expect(owner.StopScope("alice", "scope-capacity-one").revocation_retained,
           "The first scope closure did not fit its declared capacity");
    const auto full = owner.StopScope("alice", "scope-capacity-two");
    expect(!full.revocation_retained && !full.error.empty(),
           "Exhausted closure storage falsely confirmed durable revocation");
    ProcessProtocol protocol(owner);
    const auto pending = protocol.Call("alice", "process_stop_scope",
                                       {{"ownerScope", "scope-capacity-two"}});
    expect(pending.at("status") == "pending" &&
               pending.at("revocationRetained") == false,
           "The wire reported a completed revocation after closure capacity "
           "failed");
  }
}
} // namespace

int main(int argc, char **argv) {
  if (argc == 2)
    return fixture(argv[1]);
  if (argc == 4 && std::string_view(argv[1]) == "--crash-owner") {
    const auto executable = std::filesystem::canonical(argv[0]);
    ProcessSessions owner(argv[2], "alice", admission(argv[3], executable));
    const auto started =
        owner.Start("alice", request(executable, "crashed-launch-0001",
                                     "--delayed-effect"));
    wait_output(owner, started.session_id, "ready");
    ::_exit(69); // Simulate a crash after launch, before any terminal receipt.
  }
  const auto root =
      std::filesystem::temp_directory_path() /
      ("maglev-process-owners-" + std::to_string(std::random_device{}()));
  if (!std::filesystem::create_directory(root))
    throw std::runtime_error("Temporary directory collision");
  const auto executable = std::filesystem::canonical(argv[0]);
  const auto started_at = std::chrono::steady_clock::now();
  const auto phase = [&](const char *name) {
    std::cout << std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - started_at)
                     .count()
              << " ms: " << name << std::endl;
  };
  try {
    phase("separate conversation process scopes and retained cancellation");
    scope_stop_checks(root, executable);
    phase("owner admission and interactive input");
    const auto admit = admission(root, executable);
    rejects([&] { ProcessSessions denied(root / "no-admission", "alice", {}); },
            "Missing trusted admission was accepted");
    {
      phase("close unseen launch before a delayed start");
      const auto closed_request =
          request(executable, "closed-launch-0001", "--oneshot");
      const auto directory = root / "closed-launch";
      int admissions = 0;
      const auto counted_admit = [&](const ProcessStartRequest &intent) {
        ++admissions;
        return admit(intent);
      };
      std::string closed_id;
      {
        ProcessSessions owner(directory, "alice", counted_admit);
        rejects([&] { owner.AbandonStart("bob", closed_request); },
                "Another principal closed a launch");
        const auto closed = owner.AbandonStart("alice", closed_request);
        closed_id = closed.session_id;
        expect(closed.disposition == ProcessDisposition::NotStarted &&
                   closed.process.exited && admissions == 0,
               "Closing an unseen launch started a process");
        expect(owner.Start("alice", closed_request).session_id == closed_id &&
                   admissions == 0 &&
                   !std::filesystem::exists(root / "effects"),
               "A delayed launch crossed a closed identity");
        auto changed = closed_request;
        changed.arguments = {"--wait"};
        rejects([&] { owner.AbandonStart("alice", changed); },
                "Closing a launch replaced its recorded intent");
        rejects([&] { owner.Start("alice", changed); },
                "A changed launch reused a closed identity");
      }
      ProcessSessions restored(directory, "alice", counted_admit);
      expect(restored.Start("alice", closed_request).disposition ==
                     ProcessDisposition::NotStarted &&
                 admissions == 0,
             "An owner restart reopened a closed launch identity");
      const auto live_request =
          request(executable, "already-live-0001", "--wait");
      const auto live = restored.Start("alice", live_request);
      expect(restored.AbandonStart("alice", live_request).session_id ==
                     live.session_id &&
                 admissions == 1 &&
                 restored.State("alice", live.session_id).disposition ==
                     ProcessDisposition::Live,
             "Closing an admitted identity restarted or stopped its process");
      restored.Stop("alice", live.session_id);
      restored.Wait("alice", live.session_id, 5s);
    }
    {
      phase("retained refusal before process construction");
      const auto directory = root / "refused-admission";
      const auto intent =
          request(executable, "refused-launch-0001", "--oneshot");
      bool granted = false;
      unsigned attempts = 0;
      const auto permission = [&](const ProcessStartRequest &selected) {
        ++attempts;
        if (!granted)
          throw std::runtime_error(
              "The current task grant refuses this launch");
        return admit(selected);
      };
      std::string receipt;
      {
        ProcessSessions owner(directory, "alice", permission);
        const auto refused = owner.Start("alice", intent);
        receipt = refused.session_id;
        expect(refused.disposition == ProcessDisposition::NotStarted &&
                   refused.process.exited && refused.process.input_closed &&
                   refused.process.output_closed &&
                   refused.error ==
                       "The current task grant refuses this launch" &&
                   attempts == 1,
               "A pre-launch refusal became an uncertain process effect");
        granted = true;
        expect(owner.Start("alice", intent).session_id == receipt &&
                   attempts == 1 && !std::filesystem::exists(root / "effects"),
               "A later grant caused a refused identity to execute");
      }
      ProcessSessions restored(directory, "alice", permission);
      expect(restored.Start("alice", intent).disposition ==
                     ProcessDisposition::NotStarted &&
                 attempts == 1 && !std::filesystem::exists(root / "effects"),
             "Restart lost a refused launch receipt or ran its command");
      auto changed = intent;
      changed.arguments = {"--wait"};
      rejects([&] { restored.Start("alice", changed); },
              "A refused identity accepted different command bytes");
    }
    std::string completed, terminal_id;
    {
      ProcessSessionLimits limits;
      limits.output_bytes = 1024;
      ProcessSessions owner(root / "state", "alice", admit, limits);
      rejects(
          [&] {
            ProcessSessions other(root / "state", "alice", admit, limits);
          },
          "Two process owners accepted the same private state");
      auto start = request(executable, "interactive-launch-0001", "--echo");
      const auto state = owner.Start("alice", start);
      wait_output(owner, state.session_id, "ready");
      expect(owner.Wait("alice", state.session_id, 1ms).disposition ==
                 ProcessDisposition::Live,
             "Observation timeout completed a live process");
      expect(owner.Start("alice", start).session_id == state.session_id &&
                 owner.List("alice").size() == 1,
             "Repeated launch created another process");
      rejects([&] { owner.State("bob", state.session_id); },
              "Wrong principal observed a process");
      rejects(
          [&] {
            owner.Write("bob", state.session_id, "input-operation-0001",
                        "bad\n", 0ms);
          },
          "Wrong principal wrote process input");
      start.arguments = {"--oneshot"};
      rejects([&] { owner.Start("alice", start); },
              "Changed launch reused an operation ID");
      const auto input = owner.Write("alice", state.session_id,
                                     "input-operation-0001", "one\n", 1s);
      expect(input.finished && input.bytes_written == 4,
             "Interactive input receipt lost the actual write count");
      expect(owner.AbandonWrite("alice", state.session_id,
                                "input-operation-0001", "one\n")
                     .bytes_written == 4,
             "Input observation lost an applied receipt");
      rejects(
          [&] {
            owner.AbandonWrite("bob", state.session_id, "closed-input-0001",
                               "bad\n");
          },
          "Another principal closed an input identity");
      const auto closed_input = owner.AbandonWrite(
          "alice", state.session_id, "closed-input-0001", "never-deliver\n");
      expect(closed_input.finished && closed_input.bytes_written == 0 &&
                 !closed_input.error.empty(),
             "An unseen input was not closed without delivery");
      expect(owner.Write("alice", state.session_id, "closed-input-0001",
                         "never-deliver\n", 1s)
                     .bytes_written == 0,
             "A delayed closed input was delivered");
      rejects(
          [&] {
            owner.AbandonWrite("alice", state.session_id, "closed-input-0001",
                               "different\n");
          },
          "Input observation accepted a changed intent");
      expect(owner.Write("alice", state.session_id, "input-operation-0001",
                         "one\n", 1s)
                     .bytes_written == 4,
             "Repeated input did not return the original receipt");
      rejects(
          [&] {
            owner.Write("alice", state.session_id, "input-operation-0001",
                        "two\n", 1s);
          },
          "Changed input reused an operation ID");
      owner.Write("alice", state.session_id, "input-operation-0002", "two\n",
                  1s);
      expect(owner.Wait("alice", state.session_id, 5s).process.exit_code == 7,
             "Interactive fixture did not finish");
      expect(owner.Read("alice", state.session_id, 0, 1024)
                     .bytes.find("first:one;second:two") != std::string::npos,
             "Repeated delivery wrote interactive input twice");
      completed = state.session_id;

      phase("terminal snapshot and output eviction");
      const auto terminal =
          owner.Start("alice", request(executable, "terminal-launch-0001",
                                       "--terminal", ProcessMode::Terminal));
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      OwnedTerminalSnapshot screen;
      do {
        screen = owner.Terminal("alice", terminal.session_id);
        if (line(screen.frame, 2).starts_with(U"ready"))
          break;
        std::this_thread::sleep_for(5ms);
      } while (std::chrono::steady_clock::now() < deadline);
      if (!line(screen.frame, 5).starts_with(U"Привет é 界")) {
        std::cerr << "terminal offset=" << screen.output_offset
                  << ", current=" << screen.current << ", Unicode row:";
        for (const auto codepoint : line(screen.frame, 5))
          std::cerr << ' ' << std::hex << static_cast<std::uint32_t>(codepoint);
        std::cerr << std::dec << std::endl;
      }
      expect(screen.current && screen.frame.alternate_screen &&
                 line(screen.frame, 0).starts_with(U"anchor") &&
                 line(screen.frame, 2).starts_with(U"ready") &&
                 line(screen.frame, 5).starts_with(U"Привет é 界"),
             "Retained terminal lost a screen prefix after log eviction");
      const auto styled = screen.frame.cells.at(6 * screen.frame.columns);
      expect(styled.text == U"Z" && styled.bold && styled.italic &&
                 styled.underline && styled.strike && styled.conceal &&
                 styled.foreground.red == 120 &&
                 styled.foreground.green == 190 &&
                 styled.foreground.blue == 255,
             "Owner terminal snapshot lost cell style or true color");
      expect(owner.Read("alice", terminal.session_id, 0, 1024).expired,
             "Flood fixture did not expire the raw output prefix");
      phase("terminal resize and input");
      owner.Resize("alice", terminal.session_id, 12, 60);
      expect(owner.Terminal("alice", terminal.session_id).frame.columns == 60,
             "Owner resize did not update retained terminal");
      owner.Write("alice", terminal.session_id, "terminal-input-0001", "done\n",
                  1s);
      expect(owner.Wait("alice", terminal.session_id, 5s).process.exit_code ==
                 11,
             "Interactive terminal fixture did not finish");
      terminal_id = terminal.session_id;

      const auto query =
          owner.Start("alice", request(executable, "query-launch-0001",
                                       "--query", ProcessMode::Terminal));
      phase("client-independent VT query");
      const auto query_state = owner.Wait("alice", query.session_id, 5s);
      expect(query_state.process.exit_code == 33 &&
                 query_state.process.observer_error.empty(),
             "Detached terminal did not answer a cursor-position query");

      const auto waiting = owner.Start(
          "alice", request(executable, "waiting-launch-0001", "--wait"));
      wait_output(owner, waiting.session_id, "waiting");
      phase("concurrent wait and cancellation");
      auto observation = std::async(std::launch::async, [&] {
        return owner.Wait("alice", waiting.session_id, 10s);
      });
      owner.Stop("alice", waiting.session_id);
      expect(observation.wait_for(2s) == std::future_status::ready,
             "A wait blocked cancellation on the process registry");
      expect(observation.get().process.exited,
             "Cancelled process remained live");
      rejects([&] { owner.Resize("alice", terminal_id, 1000, 1000); },
              "Terminal exceeded the visible resource policy");
      rejects(
          [&] {
            owner.Read("alice", terminal_id, 0, owner.Limits().page_bytes + 1);
          },
          "Oversized output page was silently accepted");
      auto denied = request(executable, "denied-task-0001", "--oneshot");
      denied.task_id = "other-task";
      const auto refused = owner.Start("alice", denied);
      expect(refused.disposition == ProcessDisposition::NotStarted &&
                 refused.error == "Test authority denied" &&
                 refused.process.exited,
             "Denied admission lost its known no-process receipt");
    }
    {
      ProcessSessionLimits limits;
      limits.output_bytes = 1024;
      ProcessSessions owner(root / "state", "alice", admit, limits);
      phase("completed archive and snapshot recovery");
      expect(
          owner.Stop("alice", completed).process.exit_code == 7,
          "Stopping an already completed process failed after owner restart");
      expect(owner.State("alice", completed).disposition ==
                     ProcessDisposition::Finished &&
                 owner.Read("alice", completed, 0, 1024)
                         .bytes.find("first:one;second:two") !=
                     std::string::npos,
             "Completed process result or archive did not survive restart");
      const auto terminal = owner.Terminal("alice", terminal_id);
      expect(terminal.current && terminal.frame.alternate_screen &&
                 terminal.frame.columns == 60,
             "Completed terminal snapshot did not survive restart");
      const auto styled = terminal.frame.cells.at(6 * terminal.frame.columns);
      expect(styled.text == U"Z" && styled.bold && styled.italic &&
                 styled.underline && styled.strike && styled.conceal &&
                 styled.foreground.red == 120 &&
                 styled.foreground.green == 190 &&
                 styled.foreground.blue == 255,
             "Restart changed retained terminal style or true color");
      expect(
          owner.Write("alice", completed, "input-operation-0001", "one\n", 0ms)
                  .bytes_written == 4,
          "Restart lost an acknowledged input receipt");
      const auto closed_input = owner.Write(
          "alice", completed, "closed-input-0001", "never-deliver\n", 0ms);
      expect(closed_input.finished && closed_input.bytes_written == 0 &&
                 !closed_input.error.empty(),
             "Restart reopened a closed input identity");
      std::ofstream(root / "state" / (terminal_id + ".output"),
                    std::ios::binary | std::ios::trunc)
          << "changed";
      rejects([&] { owner.Read("alice", terminal_id, 0, 1024); },
              "Modified archive was accepted under its old cursor");
    }
    {
      ProcessLaunch launch;
      launch.executable = executable;
      launch.working_directory = root;
      launch.output_path = root / "observer-output";
      phase("output observer failure");
      launch.arguments = {"--observer"};
      ProcessSession process(launch, [](std::string_view) -> std::string {
        throw std::runtime_error("Injected terminal failure");
      });
      const auto state = process.Wait(5s);
      expect(state.exit_code == 17 && state.output_closed &&
                 !state.observer_error.empty() &&
                 process.Read(0, 1024).bytes.find("second") !=
                     std::string::npos,
             "Observer failure stopped draining or changed the actual exit");
    }
    {
      ProcessLaunch launch;
      launch.executable = executable;
      launch.working_directory = root;
      phase("crashed owner recovery");
      launch.output_path = root / "crash-owner-output";
      launch.arguments = {"--crash-owner", (root / "crashed-state").string(),
                          root.string()};
      ProcessSession crashing(launch);
      expect(crashing.Wait(5s).exit_code == 69,
             "Crash fixture did not stop its owner");
      const auto deadline = std::chrono::steady_clock::now() + 5s;
      while (!std::filesystem::exists(root / "crash-effects") &&
             std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(5ms);
      expect(file_bytes(root / "crash-effects") == "x",
             "Crash fixture lost the original effect");
      ProcessSessions owner(root / "crashed-state", "alice", admit);
      const auto retained =
          owner.Start("alice", request(executable, "crashed-launch-0001",
                                       "--delayed-effect"));
      expect(retained.disposition == ProcessDisposition::Interrupted &&
                 !retained.process.exit_code && !retained.error.empty(),
             "Crash was reported as successful or caused another launch");
      rejects([&] { owner.RequireResolvedChangingEffects("alice"); },
              "An unresolved process allowed a task file change");
      rejects([&] { owner.Read("alice", retained.session_id, 0, 128); },
              "A crashed ring was reopened from an unverified cursor");
      rejects(
          [&] {
            owner.Write("alice", retained.session_id, "after-crash-input-0001",
                        "repeat", 0ms);
          },
          "A stale process handle authorized input after owner restart");
      expect(owner.Start("alice", request(executable, "new-crash-launch-0001",
                                          "--delayed-effect"))
                     .disposition == ProcessDisposition::NotStarted,
             "A new ID bypassed the unresolved process effect");
      rejects([&] { owner.Reconcile("alice", retained.session_id); },
              "An unavailable Hands service was treated as a successful "
              "inspection");
      expect(file_bytes(root / "crash-effects") == "x",
             "Repeated launch duplicated the effect");
    }
    {
      phase("trusted inspection and safe observations");
      ProcessInspection proof;
      const auto scoped_admit = [&](const ProcessStartRequest &original) {
        auto launch = admit(original);
        // This exact fixture only answers a terminal query. This injected
        // adapter checks admission behavior, not a production sandbox.
        if (original.arguments == std::vector<std::string>{"--query"})
          launch.resource_access = ProcessResourceAccess::Observe;
        return launch;
      };
      ProcessSessions owner(
          root / "crashed-state", "alice", scoped_admit, {},
          [&](const std::string &, const ProcessStartRequest &original) {
            expect(original.operation_id == "crashed-launch-0001",
                   "Inspection lost the exact original process request");
            return proof;
          });
      const auto id =
          owner
              .Start("alice", request(executable, "crashed-launch-0001",
                                      "--delayed-effect"))
              .session_id;
      expect(owner.Reconcile("alice", id).disposition ==
                 ProcessDisposition::Interrupted,
             "Unknown Hands observation cleared the write barrier");
      const auto read =
          owner.Start("alice", request(executable, "pending-safe-read-0001",
                                       "--query", ProcessMode::Terminal));
      expect(
          owner.Wait("alice", read.session_id, 5s).process.exit_code == 33,
          "An unknown changing process prevented an admitted safe observation");
      proof.effect = ProcessInspectionEffect::Finished;
      proof.evidence = "injected-kernel-inspection-receipt";
      rejects([&] { owner.Reconcile("alice", id); },
              "A nonterminal inspection released an unresolved process");
      proof.process.exited = true;
      proof.process.output_closed = true;
      proof.process.exit_code = 0;
      expect(owner.Reconcile("alice", id).disposition ==
                 ProcessDisposition::Finished,
             "Trusted terminal observation did not resolve a stopped owner");
      owner.RequireResolvedChangingEffects("alice");
      const auto query =
          owner.Start("alice", request(executable, "resolved-query-0001",
                                       "--query", ProcessMode::Terminal));
      expect(owner.Wait("alice", query.session_id, 5s).process.exit_code ==
                     33 &&
                 file_bytes(root / "crash-effects") == "x",
             "Reconciliation repeated the original effect or blocked new work");
      const auto changing = owner.Start(
          "alice", request(executable, "resolved-change-0001", "--wait"));
      owner.Stop("alice", changing.session_id);
      expect(owner.Wait("alice", changing.session_id, 5s).process.exited,
             "A resolved process barrier still blocked changing admission");
    }
    {
      ProcessSessionLimits limits;
      phase("execution and storage policy");
      limits.live_sessions = 1;
      limits.records = 3;
      ProcessSessions owner(root / "limited", "alice", admit, limits);
      const auto waiting = owner.Start(
          "alice", request(executable, "budget-launch-0001", "--wait"));
      const auto refused =
          request(executable, "budget-launch-0002", "--oneshot");
      expect(owner.Start("alice", refused).disposition ==
                 ProcessDisposition::NotStarted,
             "Live-process budget was ignored");
      owner.Stop("alice", waiting.session_id);
      owner.Wait("alice", waiting.session_id, 5s);
      expect(owner.Start("alice", refused).disposition ==
                 ProcessDisposition::NotStarted,
             "Freeing process capacity reopened a refused operation identity");
      const auto once = request(executable, "budget-launch-0003", "--oneshot");
      const auto state = owner.Start("alice", once);
      owner.Wait("alice", state.session_id, 5s);
      expect(owner.Start("alice", once).session_id == state.session_id &&
                 file_bytes(root / "effects") == "x",
             "Repeated completed launch duplicated a file effect");
      rejects(
          [&] {
            owner.Start("alice",
                        request(executable, "budget-launch-0004", "--oneshot"));
          },
          "Process journal budget was ignored");
    }
    {
      phase("bounded ordered terminal input");
      ProcessSessionLimits limits;
      limits.input_receipts = 2;
      const auto directory = root / "ordered-input";
      std::string id;
      TerminalInput input;
      input.kind = TerminalInput::Kind::Text;
      input.text = U"x";
      {
        ProcessSessions owner(directory, "alice", admit, limits);
        id =
            owner
                .Start("alice", request(executable, "ordered-input-launch-0001",
                                        "--ordered", ProcessMode::Terminal))
                .session_id;
        wait_output(owner, id, "ordered-ready");
        expect(owner.InputCursor("alice", id).sequence == 0,
               "A new session invented an input sequence");
        for (std::uint64_t sequence = 1; sequence <= 32; ++sequence) {
          const auto receipt =
              owner.WriteTerminalOrdered("alice", id, sequence, input, 1s);
          expect(receipt.finished && receipt.bytes_written == 1 &&
                     receipt.error.empty(),
                 "An ordered input failed at the old lifetime receipt limit");
          expect(owner.WriteTerminalOrdered("alice", id, sequence, input, 1s)
                         .bytes_written == 1,
                 "A lost ordered-input reply could not recover its receipt");
        }
        rejects([&] { owner.WriteTerminalOrdered("alice", id, 1, input, 1s); },
                "An old input sequence was allowed to execute again");
        rejects([&] { owner.WriteTerminalOrdered("alice", id, 34, input, 1s); },
                "An out-of-order input crossed the owner cursor");
        auto changed = input;
        changed.text = U"y";
        rejects(
            [&] { owner.WriteTerminalOrdered("alice", id, 32, changed, 1s); },
            "The same input sequence changed its intent");
        rejects(
            [&] { owner.Write("alice", id, "terminal-sequence-1", "y", 1s); },
            "A raw input bypassed ordered-stream replay protection");
        input.text = U"\n";
        owner.WriteTerminalOrdered("alice", id, 33, input, 1s);
        expect(owner.Wait("alice", id, 5s).process.exit_code == 0,
               "The ordered terminal fixture did not finish");
        expect(owner.Read("alice", id, 0, 16384)
                       .bytes.find("received:" + std::string(32, 'x') +
                                   ":end") != std::string::npos,
               "Repeated or reordered input changed real process bytes");
      }
      ProcessSessions restored(directory, "alice", admit, limits);
      const auto cursor = restored.InputCursor("alice", id);
      expect(cursor.sequence == 33 && cursor.receipt &&
                 cursor.receipt->finished,
             "Owner restart lost the durable ordered-input cursor");
      expect(restored.WriteTerminalOrdered("alice", id, 33, input, 1s).finished,
             "A completed input receipt required replay after owner restart");
      rejects([&] { restored.WriteTerminalOrdered("alice", id, 1, input, 1s); },
              "Owner restart permitted an old input replay");
    }
    {
      phase("uncertain input barrier");
      ProcessSessions owner(root / "uncertain-input", "alice", admit);
      const auto waiting = owner.Start(
          "alice", request(executable, "input-failure-launch-0001", "--echo"));
      wait_output(owner, waiting.session_id, "ready");
      owner.CloseInput("alice", waiting.session_id);
      const auto failed =
          owner.Write("alice", waiting.session_id, "uncertain-input-0001",
                      "unconfirmed", 0ms);
      expect(!failed.finished && !failed.error.empty(),
             "A failed input was labelled as delivered");
      rejects(
          [&] {
            owner.Write("alice", waiting.session_id, "uncertain-input-0002",
                        "new attempt", 0ms);
          },
          "A new input ID bypassed an uncertain prior input");
      owner.Wait("alice", waiting.session_id, 5s);
    }
    {
      ProcessSessions owner(root / "blocked-input", "alice",
                            admission(root, executable));
      const auto session = owner.Start(
          "alice", request(executable, "blocked-input-0001", "--no-read"));
      wait_output(owner, session.session_id, "not-reading");
      auto writing = std::async(std::launch::async, [&] {
        return owner.Write("alice", session.session_id, "blocked-write-0001",
                           std::string(256 * 1024, 'x'), 5s);
      });
      const auto deadline = std::chrono::steady_clock::now() + 2s;
      for (;;) {
        const auto path =
            root / "blocked-input" / (session.session_id + ".json");
        if (file_bytes(path).find("blocked-write-0001") != std::string::npos)
          break;
        if (std::chrono::steady_clock::now() >= deadline)
          throw std::runtime_error("Input was not prepared");
        std::this_thread::sleep_for(5ms);
      }
      const auto before = std::chrono::steady_clock::now();
      const auto pending_input =
          owner.AbandonWrite("alice", session.session_id, "blocked-write-0001",
                             std::string(256 * 1024, 'x'));
      expect(!pending_input.finished,
             "An active input was incorrectly closed as unseen");
      owner.State("alice", session.session_id);
      owner.Stop("alice", session.session_id);
      expect(std::chrono::steady_clock::now() - before < 1s,
             "Blocked native input held the owner stop lock");
      expect(writing.wait_for(2s) == std::future_status::ready,
             "Stop did not release blocked input");
      const auto receipt = writing.get();
      expect(!receipt.finished && !receipt.error.empty(),
             "A partial input interrupted by stop was labelled delivered");
      expect(!owner
                  .AbandonWrite("alice", session.session_id,
                                "blocked-write-0001",
                                std::string(256 * 1024, 'x'))
                  .finished,
             "A partial input became a false non-delivery receipt");
      owner.Wait("alice", session.session_id, 5s);
    }
    std::filesystem::remove_all(root);
    std::cout << "Retained process owners: " << checks << " checks PASS\n";
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
}
