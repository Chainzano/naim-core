#include "naim/execution/binary_codec.h"
#include "naim/execution/detail/terminal_snapshot.h"
#include "naim/execution/process_client.h"
#include "naim/execution/process_protocol.h"
#include <chrono>
#include <fstream>
#include <future>
#include <iostream>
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
Json launch(const std::filesystem::path &executable, const std::string &id,
            const std::string &fixture, bool terminal = false) {
  return {{"operationId", id},
          {"taskId", "scratch-task"},
          {"executable", executable.string()},
          {"arguments", {fixture}},
          {"directory", "."},
          {"terminal", terminal},
          {"rows", terminal ? 200 : 24},
          {"columns", terminal ? 200 : 80}};
}
int fixture(const std::string &name) {
  if (name == "--history") {
    for (int row = 0; row < 42; ++row)
      std::cout << "history-" << row << "\r\n";
    std::cout << "history-ready" << std::flush;
    std::string line;
    std::getline(std::cin, line);
    return 0;
  }
  if (name == "--echo") {
    std::ofstream("effects", std::ios::app) << 'x';
    std::cout << "ready\n" << std::flush;
    std::string text;
    std::getline(std::cin, text);
    std::cout << "received:" << text << '\n' << std::flush;
    return 7;
  }
  if (name == "--terminal") {
    std::cout << "\033[?1049h\033[2J";
    for (int row = 0; row < 200; ++row) {
      std::cout << "\033[" << row + 1 << ";1H";
      for (int column = 0; column < 199; ++column) {
        const unsigned color = 1 + row * 200 + column;
        std::cout << "\033[38;2;" << (color >> 16) << ';'
                  << ((color >> 8) & 255) << ';' << (color & 255) << "mX";
      }
    }
    std::cout << "\033[0m\033[1;1Hready" << std::flush;
    std::string text;
    std::getline(std::cin, text);
    std::cout << "\033[2;1Hchanged" << std::flush;
    return 11;
  }
  if (name == "--keys") {
    termios settings{};
    if (::tcgetattr(STDIN_FILENO, &settings) != 0)
      return 92;
    settings.c_lflag &= ~(ICANON | ECHO);
    settings.c_cc[VMIN] = 1;
    settings.c_cc[VTIME] = 0;
    if (::tcsetattr(STDIN_FILENO, TCSANOW, &settings) != 0)
      return 93;
    auto read = [](std::size_t count) {
      std::string bytes(count, '\0');
      std::cin.read(bytes.data(), count);
      if (std::cin.gcount() != static_cast<std::streamsize>(count))
        throw std::runtime_error("Terminal key fixture input ended early");
      return bytes;
    };
    std::cout << "\033[?1h\033[?2004h\033[?1004hkeys-ready" << std::flush;
    const auto application = read(3);
    std::cout << "\033[?1lnormal-ready" << std::flush;
    const auto normal = read(3);
    const auto paste = read(14);
    const auto focus = read(3);
    std::cout << "application=" << encode_binary_base64(application)
              << ";normal=" << encode_binary_base64(normal)
              << ";paste=" << encode_binary_base64(paste)
              << ";focus=" << encode_binary_base64(focus) << std::flush;
    return 0;
  }
  if (name == "--wait") {
    std::string text;
    std::getline(std::cin, text);
    return 0;
  }
  return 91;
}
std::string read_file(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input),
          std::istreambuf_iterator<char>()};
}
} // namespace
int main(int argc, char **argv) {
  if (argc > 1)
    return fixture(argv[1]);
  const auto executable = std::filesystem::canonical(argv[0]);
  std::string pattern = (std::filesystem::temp_directory_path() /
                         "maglev-process-protocol-XXXXXX")
                            .string();
  if (!::mkdtemp(pattern.data()))
    throw std::runtime_error("Scratch directory failed");
  const std::filesystem::path root(pattern);
  try {
    const auto started_at = std::chrono::steady_clock::now();
    const auto step = [&](const char *name) {
      std::cerr << "process protocol: " << name << " at "
                << std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - started_at)
                       .count()
                << " ms\n";
    };
    int admissions = 0;
    ProcessSessionLimits limits;
    limits.output_bytes = 8192;
    ProcessSessions owner(
        root / "owner", "alice",
        [&](const ProcessStartRequest &request) {
          // This is a scratch fixture admission, not a production sandbox.
          ++admissions;
          if (request.executable != executable ||
              request.task_id != "scratch-task")
            throw std::runtime_error("Scratch admission denied");
          ProcessLaunch result;
          result.executable = executable;
          result.arguments = request.arguments;
          result.working_directory = root;
          return result;
        },
        limits);
    ProcessProtocol protocol(owner, {4096, 8 * 1024 * 1024, 1});
    auto call = [&](const std::string &operation, const Json &request) {
      auto response = protocol.Call("alice", operation, request);
      expect(response.dump().size() < 1024 * 1024,
             "A process response exceeds the control frame");
      return response;
    };
    expect(is_process_session_operation("process_start") &&
               !is_process_session_operation("exec"),
           "The structural process registry differs");
    expect(call("process_list", Json::object()).at("sessions").empty(),
           "A fresh owner has sessions");
    {
      const auto request = launch(executable, "closed-wire-0001", "--echo");
      const auto before = admissions;
      const auto closed = call("process_abandon_start", request).at("session");
      expect(closed.at("disposition") == "not_started" &&
                 call("process_start", request).at("session").at("sessionId") ==
                     closed.at("sessionId") &&
                 admissions == before,
             "The wire reopened an unseen launch after closure");
      rejects([&] { protocol.Call("bob", "process_abandon_start", request); },
              "Another principal closed a wire launch");
      auto changed = request;
      changed["arguments"] = {"--wait"};
      rejects([&] { call("process_abandon_start", changed); },
              "A closed wire identity accepted changed arguments");
    }
    auto request = launch(executable, "start-echo-000001", "--echo");
    auto forbidden = request;
    forbidden["environment"] = {{"LD_PRELOAD", "outside"}};
    rejects([&] { call("process_start", forbidden); },
            "The wire selected an environment");
    forbidden = request;
    forbidden["principal"] = "alice";
    rejects([&] { protocol.Call("bob", "process_start", forbidden); },
            "The wire selected a principal");
    rejects([&] { protocol.Call("bob", "process_start", request); },
            "Another principal started a process");
    forbidden = request;
    forbidden["taskId"] = "ungranted-task";
    forbidden["operationId"] = "denied-wire-task-0001";
    const auto refused = call("process_start", forbidden);
    expect(refused.at("status") == "error" &&
               refused.at("code") == "process_not_started" &&
               refused.at("session").at("disposition") == "not_started" &&
               refused.at("session").at("error") == "Scratch admission denied",
           "The process route bypassed admission or lost its known refusal");
    forbidden = request;
    forbidden["rows"] = -1;
    rejects([&] { call("process_start", forbidden); },
            "Negative terminal dimensions wrapped");
    const auto started = call("process_start", request).at("session");
    const auto session = started.at("sessionId").get<std::string>();
    const Json selected{{"sessionId", session}};
    const auto admitted = admissions;
    expect(call("process_start", request).at("session").at("sessionId") ==
                   session &&
               admissions == admitted,
           "A duplicate launch ran admission or another process");
    forbidden = request;
    forbidden["arguments"] = {"--wait"};
    rejects([&] { call("process_start", forbidden); },
            "Changed launch intent reused an ID");
    const auto timed =
        call("process_wait", {{"sessionId", session}, {"timeoutMs", 5}});
    expect(timed.at("waitTimedOut") &&
               !timed.at("session").at("exited").get<bool>(),
           "Observation timeout reported process completion");
    rejects(
        [&] {
          call("process_wait", {{"sessionId", session}, {"timeoutMs", -1}});
        },
        "Negative wait wrapped");
    const Json input{{"sessionId", session},
                     {"operationId", "echo-input-000001"},
                     {"contentBase64", encode_binary_base64("one\n")},
                     {"timeoutMs", 1000}};
    const auto written = call("process_write", input).at("input");
    expect(written.at("finished") && written.at("bytesWritten") == 4,
           "Input delivery receipt differs");
    expect(call("process_write", input).at("input") == written,
           "Lost input reply repeated input");
    expect(call("process_abandon_input", input).at("input") == written &&
               written.at("effect") == "applied",
           "Raw input recovery changed the applied receipt");
    auto unseen = input;
    unseen["operationId"] = "unseen-input-0001";
    const auto closed_input = call("process_abandon_input", unseen).at("input");
    expect(closed_input.at("effect") == "not_applied" &&
               closed_input.at("bytesWritten") == 0 &&
               call("process_write", unseen).at("input") == closed_input,
           "Closing unseen input allowed later delivery");
    forbidden = input;
    forbidden["contentBase64"] = encode_binary_base64("two\n");
    rejects([&] { call("process_write", forbidden); },
            "Changed input reused a receipt");
    const auto finished =
        call("process_wait", {{"sessionId", session}, {"timeoutMs", 5000}})
            .at("session");
    expect(finished.at("exitCode") == 7 &&
               finished.at("disposition") == "finished",
           "The native exit was lost");
    auto output = call("process_read",
                       {{"sessionId", session}, {"cursor", 0}, {"count", 4096}})
                      .at("output");
    expect(decode_binary_base64(output.at("contentBase64").get<std::string>())
                   .find("received:one") != std::string::npos,
           "Paged output differs from native output");
    expect(read_file(root / "effects") == "x",
           "The process effect was repeated");
    rejects([&] { protocol.Call("bob", "process_state", selected); },
            "Another principal observed a session");
    rejects(
        [&] {
          call("process_read",
               {{"sessionId", session}, {"cursor", -1}, {"count", 1}});
        },
        "Negative output cursor wrapped");
    rejects(
        [&] {
          call("process_read",
               {{"sessionId", session}, {"cursor", 0}, {"count", 4097}});
        },
        "An oversized output page was accepted");
    step("pipe complete");
    const auto terminal =
        call("process_start",
             launch(executable, "terminal-start-0001", "--terminal", true))
            .at("session")
            .at("sessionId")
            .get<std::string>();
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (;;) {
      const auto tail = owner.Read("alice", terminal, 0, 8192);
      if (tail.bytes.find("ready") != std::string::npos)
        break;
      if (std::chrono::steady_clock::now() >= deadline)
        throw std::runtime_error("Terminal fixture not ready");
      std::this_thread::sleep_for(5ms);
    }
    step("large terminal ready");
    const Json capture{{"sessionId", terminal},
                       {"captureId", "capture-screen-0001"}};
    step("capture start");
    const auto descriptor =
        call("process_terminal_capture", capture).at("snapshot");
    expect(descriptor.at("encodedBytes").get<std::size_t>() > 1024 * 1024,
           "The terminal fixture did not require snapshot paging");
    expect(call("process_terminal_capture", capture).at("snapshot") ==
               descriptor,
           "A repeated capture changed source after a lost reply");
    rejects(
        [&] {
          call("process_terminal_capture",
               {{"sessionId", terminal}, {"captureId", "capture-screen-0002"}});
        },
        "The active snapshot limit was ignored");
    call("process_write", {{"sessionId", terminal},
                           {"operationId", "terminal-input-0001"},
                           {"contentBase64", encode_binary_base64("go\n")},
                           {"timeoutMs", 1000}});
    expect(call("process_wait", {{"sessionId", terminal}, {"timeoutMs", 5000}})
                   .at("session")
                   .at("exitCode") == 11,
           "Terminal fixture did not finish");
    step("download start");
    std::string encoded;
    while (encoded.size() < descriptor.at("encodedBytes").get<std::size_t>()) {
      const auto part = call("process_terminal_part",
                             {{"sessionId", terminal},
                              {"snapshotId", descriptor.at("snapshotId")},
                              {"offset", encoded.size()},
                              {"count", 4096}});
      expect(part.at("snapshot") == descriptor &&
                 part.at("offset") == encoded.size(),
             "A snapshot part changed source");
      encoded += part.at("encodedPart").get<std::string>();
    }
    step("decode start");
    const auto screen = detail::decode_terminal_snapshot(encoded, limits);
    expect(screen.frame.rows == 200 && screen.frame.columns == 200 &&
               screen.frame.alternate_screen &&
               screen.output_offset == descriptor.at("outputOffset"),
           "Retained terminal metadata differs");
    expect(screen.frame.cells[200].text == U"X",
           "A later frame replaced the captured version");
    const auto color = screen.frame.cells[200].foreground;
    expect(color.red == 0 && color.green == 0 && color.blue == 201,
           "Terminal colors were lost");
    rejects(
        [&] {
          call("process_terminal_part",
               {{"sessionId", session},
                {"snapshotId", descriptor.at("snapshotId")},
                {"offset", 0},
                {"count", 1}});
        },
        "Another session read a snapshot");
    rejects(
        [&] {
          protocol.Call("bob", "process_terminal_part",
                        {{"sessionId", terminal},
                         {"snapshotId", descriptor.at("snapshotId")},
                         {"offset", 0},
                         {"count", 1}});
        },
        "Another principal read a snapshot");
    call("process_terminal_release", capture);
    const auto hydrated =
        request_terminal_snapshot(call, terminal, "client-screen-capture-0001");
    expect(hydrated.at("snapshot").at("sessionId") == terminal &&
               !hydrated.at("encodedFrame").get<std::string>().empty(),
           "The native client did not assemble a terminal frame");
    for (const auto fault :
         {"source", "offset", "short", "lost_ack", "viewport"}) {
      bool released = false;
      const auto broken = [&](const std::string &operation,
                              const Json &argument) {
        auto response = call(operation, argument);
        if (operation == "process_terminal_release")
          released = true;
        if (operation == "process_terminal_capture" &&
            std::string(fault) == "lost_ack")
          throw std::runtime_error("Lost capture acknowledgement");
        if (operation == "process_terminal_capture" &&
            std::string(fault) == "viewport")
          response["snapshot"]["historyOffset"] = 1;
        if (operation == "process_terminal_part") {
          if (std::string(fault) == "source")
            response["snapshot"]["sessionId"] = session;
          else if (std::string(fault) == "offset")
            response["offset"] = argument.at("offset").get<std::size_t>() + 1;
          else if (std::string(fault) == "short")
            response["encodedPart"].get_ref<std::string &>().pop_back();
        }
        return response;
      };
      rejects(
          [&] {
            request_terminal_snapshot(broken, terminal,
                                      "client-broken-capture-0001");
          },
          "The client displayed a mixed or incomplete terminal snapshot");
      expect(released,
             "A failed capture did not release its bounded owner slot");
    }
    const auto lost_cleanup = [&](const std::string &operation,
                                  const Json &argument) {
      if (operation == "process_terminal_release")
        throw std::runtime_error("Owner disconnected before cleanup");
      return call(operation, argument);
    };
    const auto retained_frame = request_terminal_snapshot(
        lost_cleanup, terminal, "client-retained-capture-0001");
    expect(retained_frame.contains("snapshotCleanupError") &&
               !retained_frame.at("encodedFrame").get<std::string>().empty(),
           "Lost cleanup discarded a verified terminal frame");
    call("process_terminal_release",
         {{"sessionId", terminal},
          {"captureId", "client-retained-capture-0001"}});
    call("process_terminal_release", capture);
    call("process_terminal_release", capture);
    rejects(
        [&] {
          call("process_terminal_part",
               {{"sessionId", terminal},
                {"snapshotId", descriptor.at("snapshotId")},
                {"offset", 0},
                {"count", 1}});
        },
        "Released snapshot bytes remain readable");
    expect(call("process_terminal_capture",
                {{"sessionId", terminal}, {"captureId", "capture-screen-0002"}})
                   .at("snapshot")
                   .at("snapshotId") != descriptor.at("snapshotId"),
           "Release did not free snapshot capacity");
    step("large snapshot complete");
    auto history_request =
        launch(executable, "history-start-0001", "--history", true);
    history_request["rows"] = 6;
    history_request["columns"] = 40;
    const auto history_session = call("process_start", history_request)
                                     .at("session")
                                     .at("sessionId")
                                     .get<std::string>();
    const auto history_until = std::chrono::steady_clock::now() + 3s;
    while (owner.Read("alice", history_session, 0, 8192)
               .bytes.find("history-ready") == std::string::npos) {
      expect(std::chrono::steady_clock::now() < history_until,
             "History fixture did not produce its output");
      std::this_thread::sleep_for(5ms);
    }
    ProcessProtocol history_protocol(owner, {4096, 1024 * 1024, 1, 80ms});
    const auto history_call = [&](const std::string &operation,
                                  const Json &argument) {
      return history_protocol.Call("alice", operation, argument);
    };
    const auto history_page = request_terminal_snapshot(
        history_call, history_session, "history-page-capture-0001", 1024 * 1024,
        2000);
    const auto history_frame =
        detail::decode_terminal_snapshot(history_page.at("encodedFrame"), {})
            .frame;
    std::u32string first_line;
    for (int column = 0; column < history_frame.columns; ++column)
      first_line += history_frame.cells[column].text;
    expect(first_line.starts_with(U"history-0") &&
               !history_frame.cursor_visible &&
               history_page.at("snapshot").at("historySize").get<int>() >= 36,
           "The remote history viewport did not contain retained output");
    const Json stale_capture{{"sessionId", history_session},
                             {"captureId", "history-idle-capture-0001"},
                             {"historyOffset", 1}};
    const auto stale =
        history_call("process_terminal_capture", stale_capture).at("snapshot");
    auto changed_capture = stale_capture;
    changed_capture["historyOffset"] = 2;
    rejects([&] { history_call("process_terminal_capture", changed_capture); },
            "A retained capture changed its viewport");
    std::this_thread::sleep_for(120ms);
    rejects(
        [&] {
          history_call("process_terminal_part",
                       {{"sessionId", history_session},
                        {"snapshotId", stale.at("snapshotId")},
                        {"offset", 0},
                        {"count", 1}});
        },
        "Expired snapshot bytes remained readable");
    expect(request_terminal_snapshot(history_call, history_session,
                                     "history-idle-capture-0002")
                   .at("snapshot")
                   .at("historyOffset") == 0,
           "A lost cleanup permanently consumed the snapshot quota");
    call("process_stop", {{"sessionId", history_session}});
    auto keys_request = launch(executable, "keys-start-000001", "--keys", true);
    keys_request["rows"] = 8;
    keys_request["columns"] = 80;
    const auto keys_session = call("process_start", keys_request)
                                  .at("session")
                                  .at("sessionId")
                                  .get<std::string>();
    auto wait_text = [&](const std::string &text) {
      const auto end = std::chrono::steady_clock::now() + 5s;
      for (;;) {
        if (owner.Read("alice", keys_session, 0, 8192).bytes.find(text) !=
            std::string::npos)
          break;
        if (std::chrono::steady_clock::now() >= end)
          throw std::runtime_error("Key fixture output did not arrive");
        std::this_thread::sleep_for(5ms);
      }
    };
    wait_text("keys-ready");
    Json key_input{
        {"sessionId", keys_session},
        {"operationId", "keys-input-000001"},
        {"input", {{"type", "key"}, {"key", "up"}, {"modifiers", 0}}},
        {"timeoutMs", 1000}};
    const auto key_receipt =
        call("process_terminal_input", key_input).at("input");
    expect(key_receipt.at("finished") && key_receipt.at("bytesWritten") == 3,
           "Owner key encoding failed");
    wait_text("normal-ready");
    expect(call("process_terminal_input", key_input).at("input") == key_receipt,
           "A key retry was re-encoded in the new application mode");
    const Json ordered_key{{"sessionId", keys_session},
                           {"sequence", 1},
                           {"input", key_input.at("input")},
                           {"timeoutMs", 1000}};
    const auto ordered_receipt =
        call("process_terminal_ordered_input", ordered_key);
    expect(
        ordered_receipt.at("sequence") == 1 &&
            ordered_receipt.at("input").at("finished") &&
            call("process_terminal_ordered_input", ordered_key).at("input") ==
                ordered_receipt.at("input"),
        "The ordered protocol repeated input after its reply was lost");
    expect(call("process_input_cursor", {{"sessionId", keys_session}})
                   .at("inputCursor")
                   .at("sequence") == 1,
           "A reconnect could not open the current ordered-input receipt");
    key_input["operationId"] = "keys-input-000003";
    key_input["input"] = {{"type", "paste"}, {"codepoints", {233}}};
    call("process_terminal_input", key_input);
    key_input["operationId"] = "keys-input-000004";
    key_input["input"] = {{"type", "focus"}, {"focused", true}};
    call("process_terminal_input", key_input);
    expect(
        call("process_wait", {{"sessionId", keys_session}, {"timeoutMs", 5000}})
                .at("session")
                .at("exitCode") == 0,
        "Typed terminal fixture failed");
    const auto key_output = owner.Read("alice", keys_session, 0, 8192).bytes;
    expect(
        key_output.find(
            "application=" + encode_binary_base64("\033OA") +
            ";normal=" + encode_binary_base64("\033[A") +
            ";paste=" + encode_binary_base64("\033[200~é\033[201~") +
            ";focus=" + encode_binary_base64("\033[I")) != std::string::npos,
        "Owner parser modes were not used for cursor, paste and focus input");
    key_input["operationId"] = "invalid-key-input-01";
    key_input["input"] = {{"type", "paste"}, {"codepoints", {0xd800}}};
    rejects([&] { call("process_terminal_input", key_input); },
            "A surrogate became terminal input");
    key_input["input"] = {{"type", "key"}, {"key", "up"}, {"modifiers", -1}};
    rejects([&] { call("process_terminal_input", key_input); },
            "Negative key modifiers wrapped");
    step("typed input complete");
    const auto waiting =
        call("process_start",
             launch(executable, "waiting-start-0001", "--wait"))
            .at("session")
            .at("sessionId")
            .get<std::string>();
    auto wait = std::async(std::launch::async, [&] {
      return protocol.Call("alice", "process_wait",
                           {{"sessionId", waiting}, {"timeoutMs", 5000}});
    });
    std::this_thread::sleep_for(20ms);
    call("process_stop", {{"sessionId", waiting}});
    expect(wait.wait_for(2s) == std::future_status::ready &&
               wait.get().at("session").at("exited"),
           "A wait blocked stop or stop claimed rollback");
    const auto retained = call("process_list", Json::object()).at("sessions");
    bool retained_refusal = false;
    for (const auto &item : retained)
      if (item.at("sessionId") == refused.at("session").at("sessionId"))
        retained_refusal = item.at("disposition") == "not_started";
    expect(retained.size() == 7 && retained_refusal,
           "A view-independent session disappeared");
    std::cout << "Native process protocol: " << checks << " checks PASS\n";
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
}
