#include "naim/execution/binary_codec.h"
#include "naim/execution/buffer_diff.h"
#include "naim/execution/linux_sandbox.h"
#include <fstream>
#include <future>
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
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    char pattern[] = "/tmp/naim-diff-XXXXXX";
    const auto created = ::mkdtemp(pattern);
    if (!created)
      throw std::runtime_error(
          "The diff fixture cannot create private storage");
    root = std::filesystem::canonical(created);
  }
  ~Scratch() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
};
} // namespace
int main(int argc, char **argv) {
  const char *phase = "setup";
  try {
    if (argc > 1 && std::string(argv[1]) == "--no-pager") {
      // A fixed scratch-only executable tests real process cancellation.
      std::ofstream("started") << "ready";
      std::this_thread::sleep_for(2s);
      return 1;
    }
    Scratch scratch;
    const auto executable = std::filesystem::canonical(argv[0]);
    const std::filesystem::path git = "/usr/bin/git";
    const bool sandbox = argc == 3 && std::string(argv[1]) == "--sandbox";
    const BufferDiffAdmission admit = [&](const ProcessLaunch &proposed) {
      expect(proposed.executable == git ||
                 (!sandbox && proposed.executable == executable),
             "The fixture was asked to admit another utility");
      expect(proposed.working_directory.parent_path() == scratch.root,
             "The fixture was asked to read another capture folder");
      if (!sandbox)
        return proposed; // Test adapter only; this does not qualify
                         // confinement.
      LinuxSandboxScope scope;
      scope.task_id = "buffer-diff-sandbox";
      scope.launcher = argv[2];
      scope.workspace = proposed.working_directory;
      scope.access = ProcessResourceAccess::Observe;
      scope.environment = proposed.environment;
      scope.runtime_limit = proposed.runtime_limit;
      for (const auto *path :
           {"/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc/ld.so.cache"})
        if (std::filesystem::exists(path))
          scope.runtime.push_back({path, path});
      ProcessStartRequest request;
      request.task_id = scope.task_id;
      request.operation_id = "diff-fixture-operation-0001";
      request.executable = proposed.executable;
      request.arguments = proposed.arguments;
      request.working_directory = ".";
      return LinuxSandbox(std::move(scope)).Admit(request);
    };
    const FileVersion before{
        "before", "\xEF\xBB\xBFold\r\n$(touch unintended)\r\n", true};
    const FileVersion after{
        "after", "\xEF\xBB\xBFПривет\r\n$(touch unintended)\r\n", true};
    const auto result = compare_buffer_versions(
        scratch.root / "literal folder\nname", git, before, after, admit);
    const auto patch =
        decode_binary_base64(result.at("patchBase64").get<std::string>());
    expect(result.at("status") == "ok" && result.at("changed") &&
               patch.find("Привет\r\n") != std::string::npos,
           "The exact buffer diff lost Unicode or CRLF");
    expect(!std::filesystem::exists(scratch.root / "literal folder\nname") &&
               !std::filesystem::exists(scratch.root / "unintended"),
           "The diff retained scratch data or executed source text");
    const auto unchanged = compare_buffer_versions(
        scratch.root / "unchanged", "/missing/git", before, before, {});
    expect(!unchanged.at("changed").get<bool>() &&
               unchanged.at("patchBase64") == "" &&
               !std::filesystem::exists(scratch.root / "unchanged"),
           "Unchanged buffers launched a utility or created scratch data");
    expect(compare_buffer_versions(scratch.root / "no-admission", git, before,
                                   after, {})
                   .at("code") == "diff_admission_unavailable",
           "Missing Hands admission fell back to an unconfined process");
    const FileVersion binary_before{"binary-before", std::string("a\0b", 3),
                                    true};
    const FileVersion binary_after{"binary-after", std::string("a\0c", 3),
                                   true};
    const auto binary = compare_buffer_versions(
        scratch.root / "binary", git, binary_before, binary_after, admit);
    expect(decode_binary_base64(binary.at("patchBase64").get<std::string>())
                   .find("GIT binary patch") != std::string::npos,
           "Binary changes were converted to text or omitted");
    const auto empty = compare_buffer_versions(scratch.root / "new-empty", git,
                                               {"absent", "", false},
                                               {"new-empty", "", true}, admit);
    expect(empty.at("changed").get<bool>() &&
               !empty.at("beforeExists").get<bool>() &&
               empty.at("afterExists").get<bool>(),
           "A new empty file was treated as an unchanged absent file");
    BufferDiffPolicy policy;
    auto invalid = after;
    invalid.revision = before.revision;
    bool reused_revision = false;
    try {
      compare_buffer_versions(scratch.root / "wrong-revision", git, before,
                              invalid, admit);
    } catch (const std::exception &) {
      reused_revision = true;
    }
    expect(reused_revision, "One revision identified different captured bytes");
    phase = "output limit";
    policy.patch_bytes = 16;
    const auto limited = compare_buffer_versions(
        scratch.root / "output-limit", git, before, after, admit, policy);
    expect(limited.at("code") == "diff_output_limit" &&
               !limited.contains("patchBase64"),
           "An incomplete patch was presented as a full diff");
    policy = {};
    policy.input_bytes = 1;
    expect(compare_buffer_versions(scratch.root / "input-limit", git, before,
                                   after, admit, policy)
                   .at("code") == "diff_input_limit",
           "The input policy did not bound the diff");
    const auto collision = scratch.root / "collision";
    std::filesystem::create_directory(collision);
    std::ofstream(collision / "keep") << "keep";
    bool rejected = false;
    try {
      compare_buffer_versions(collision, git, before, after, admit);
    } catch (const std::exception &) {
      rejected = true;
    }
    expect(rejected && std::filesystem::exists(collision / "keep"),
           "A repeated scratch path deleted an existing folder");
    if (!sandbox) {
      phase = "runtime limit";
      policy = {};
      policy.runtime = 50ms;
      expect(compare_buffer_versions(scratch.root / "timeout", executable,
                                     before, after, admit, policy)
                     .at("code") == "diff_time_limit",
             "The diff time policy did not stop its real utility process");
      std::stop_source cancel;
      phase = "cancellation";
      policy = {};
      policy.cancellation = cancel.get_token();
      const auto folder = scratch.root / "cancel";
      auto future = std::async(std::launch::async, [&] {
        return compare_buffer_versions(folder, executable, before, after, admit,
                                       policy);
      });
      const auto until = std::chrono::steady_clock::now() + 3s;
      while (!std::filesystem::exists(folder / "started") &&
             std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(5ms);
      expect(std::filesystem::exists(folder / "started"),
             "The cancellable utility did not reach its real process");
      cancel.request_stop();
      expect(future.wait_for(1s) == std::future_status::ready &&
                 future.get().at("status") == "cancelled" &&
                 !std::filesystem::exists(folder),
             "Cancellation did not stop the real utility and release scratch "
             "data");
    }
    std::cout << (sandbox ? "Isolated Git buffer diff" : "Exact buffer diff")
              << ": bytes, versions, binary data, storage bounds and ownership "
                 "PASS\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << phase << ": " << error.what() << '\n';
    return 1;
  }
}
