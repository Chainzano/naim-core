#include "naim/execution/reviewed_file_changes.h"
#include <iostream>
#include <unistd.h>

using namespace naim::execution;
namespace {
void expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void rejects(F run, const char *message) {
  bool failed = false;
  try {
    run();
  } catch (const std::exception &) {
    failed = true;
  }
  expect(failed, message);
}
struct Scratch {
  std::filesystem::path root;
  Scratch() {
    char pattern[] = "/tmp/naim-reviewed-XXXXXX";
    auto value = ::mkdtemp(pattern);
    if (!value)
      throw std::runtime_error("Cannot create review fixture");
    root = std::filesystem::canonical(value);
  }
  ~Scratch() {
    std::error_code error;
    std::filesystem::remove_all(root, error);
  }
};
std::string review(ReviewedFileChanges &owner, const FileVersion &target) {
  const auto result =
      owner.Prepare("script.sh", owner.Read("script.sh"), target);
  expect(result.at("status") == "ok", "Cannot prepare an exact file review");
  return result.at("reviewId").get<std::string>();
}
void phase(const std::filesystem::path &state, const std::string &id) {
  const auto path = id + ".json";
  auto record =
      Json::parse(TaskFile(state / "reviews", path, {}).read_bytes(65536));
  record["phase"] = "admitted";
  TaskFile::write(state / "reviews", path, record.dump(), {});
}
} // namespace
int main() try {
  Scratch scratch;
  const auto source = scratch.root / "source", state = scratch.root / "state";
  std::filesystem::create_directory(source);
  TaskFile::write(source, "script.sh", "original\r\n", {}, 0600);
  const FileVersion target{"target", "#!/bin/sh\n# Привет\r\n", true, 0750};
  ReviewedFileChanges owner(source, state, "user", "binding", {});
  const auto before = owner.Read("script.sh");
  const auto first = review(owner, target);
  expect(owner.Read("script.sh") == before, "Review changed the original");
  expect(owner.Apply(first).at("effect") == "applied" &&
             owner.Read("script.sh").bytes == target.bytes &&
             owner.Read("script.sh").permissions == 0750,
         "Apply lost exact bytes or executable permissions");
  WorkspaceFiles journal(source, state / "files", "user", {});
  expect(journal.Checkpoint(first) == before,
         "Apply lost its source checkpoint");
  TaskFile::write(source, "script.sh", "outside change", {}, 0600);
  ReviewedFileChanges restarted(source, state, "user", "binding", {});
  expect(restarted.Apply(first).at("effect") == "applied" &&
             restarted.Check(first).at("file").at("permissions") == 0750 &&
             restarted.Read("script.sh").bytes == "outside change",
         "Restart or a repeated apply overwrote a later original version");
  const auto cancelled = review(restarted, target);
  expect(restarted.Check(cancelled).at("effect") == "not_applied" &&
             restarted.Apply(cancelled).at("effect") == "not_applied" &&
             restarted.Read("script.sh").bytes == "outside change",
         "A delayed apply bypassed its closed intent");
  const auto conflict = review(restarted, target);
  std::filesystem::permissions(source / "script.sh",
                               std::filesystem::perms(0640));
  expect(restarted.Apply(conflict).at("effect") == "not_applied" &&
             restarted.Read("script.sh").permissions == 0640,
         "Apply ignored an outside permissions-only conflict");
  expect(restarted.Prepare("script.sh", before, target).at("status") ==
             "conflict",
         "An already stale original was admitted for review");
  const auto before_effect = review(restarted, target);
  phase(state, before_effect); // Head stopped before it called the file owner.
  expect(restarted.Check(before_effect).at("effect") == "not_applied" &&
             restarted.Apply(before_effect).at("effect") == "not_applied",
         "Recovery started an unsubmitted source write");
  const auto after_effect = review(restarted, target);
  const auto expected = restarted.Read("script.sh");
  phase(state, after_effect); // File owner committed, Head lost its reply.
  expect(journal.Save("script.sh", {after_effect, expected.revision,
                                    target.bytes, true, target.permissions})
                 .effect == FileSaveEffect::Applied,
         "The effect-loss fixture did not write its real file");
  TaskFile::write(source, "script.sh", "later edit", {}, 0600);
  expect(restarted.Check(after_effect).at("effect") == "applied" &&
             restarted.Read("script.sh").bytes == "later edit",
         "Lost-reply recovery wrote again or lost the historical receipt");
  ReviewedFileChanges other(source, state, "user", "another-binding", {});
  rejects([&] { other.Apply(first); }, "Another task consumed this review");
  rejects([&] { restarted.Apply("../escape"); },
          "A review ID escaped private storage");
  auto bad = target;
  bad.permissions = 04755;
  rejects([&] { review(restarted, bad); },
          "Privileged file bits entered a review");
  ReviewedFileLimits limits;
  limits.records = 1;
  ReviewedFileChanges bounded(source, scratch.root / "bounded", "user",
                              "binding", {}, limits);
  review(bounded, target);
  expect(bounded.Prepare("script.sh", bounded.Read("script.sh"), target)
                 .at("code") == "review_storage_limit",
         "File review storage did not enforce its record policy");
  std::cout << "Reviewed source changes: exact mode, conflicts, checkpoints, "
               "lost replies and closed intents PASS\n";
  return 0;
} catch (const std::exception &error) {
  std::cerr << error.what() << '\n';
  return 1;
}
