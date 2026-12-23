#include "naim/host/app/hostd_self_update_support.h"

#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

bool Contains(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

// The first three commands of the script change the compose file. Runs them on
// a real file and gives the new text, or nothing if the script stops.
std::optional<std::string> UpdateComposeFile(const std::string& text, const std::string& program,
                                             const std::string& image) {
  const auto folder = std::filesystem::temp_directory_path() /
                      ("naim-self-update-" + std::to_string(getpid()));
  std::filesystem::create_directories(folder);
  const auto compose = folder / "docker-compose.yml";
  std::ofstream(compose) << text;
  naim::hostd::HostdSelfUpdateRequest request;
  request.release_tag = "r1";
  request.node_name = "n1";
  request.program = program;
  request.image = image;
  request.hostd_root = folder;
  request.compose_file = compose;
  const bool has_image = naim::hostd::HostdSelfUpdateSupport::HasImage(compose, program);
  const auto script = naim::hostd::HostdSelfUpdateSupport().BuildPlan(request).script_content;
  const auto change = folder / "change.sh";
  std::ofstream(change) << script.substr(0, script.find("sleep 2"));
  const bool changed = std::system(("bash '" + change.string() + "'").c_str()) == 0;
  std::ifstream input(compose);
  const std::string result{std::istreambuf_iterator<char>(input), {}};
  std::filesystem::remove_all(folder);
  Expect(changed == has_image, "the check and the script do not agree about " + text);
  return changed ? std::optional(result) : std::nullopt;
}

void TestComposeFileChange() {
  const auto file = [](const std::string& image) {
    return "services:\n  naim-hostd:\n    image: " + image +
           "\n    restart: always\n  other:\n    image: registry.example/naim/web-ui:1\n";
  };
  const std::string digest = "@sha256:" + std::string(64, 'a');
  for (const std::string image :
       {"localhost:5000/naim/naim-cli:old", "registry.example:5000/a/b/naim-cli:old",
        "naim-cli", "localhost:5000/naim/naim-cli-vulkan"}) {
    for (const auto& version : {std::string(), digest}) {
      const auto current = image.ends_with(":old") ? image : image + version;
      const auto changed =
          UpdateComposeFile(file(current), "naim-cli", "localhost:5000/naim/naim-cli" + digest);
      Expect(changed == file("localhost:5000/naim/naim-cli" + digest),
             "the image " + current + " does not change correctly");
    }
  }
  Expect(UpdateComposeFile(file("localhost:5000/naim/hostd-vulkan:old"), "hostd", "x/hostd:new") ==
             file("x/hostd:new"),
         "the hostd of another backend does not change correctly");
  Expect(!UpdateComposeFile(file("localhost:5000/naim/hostd:old"), "naim-cli", "x/naim-cli:new"),
         "the image of another program is accepted");
  Expect(!UpdateComposeFile(file("localhost:5000/naim/my-naim-cli:old"), "naim-cli", "x/naim-cli:1"),
         "an image with a similar name is accepted");
}

void TestPullUpdateImage() {
  namespace fs = std::filesystem;
  struct TempDirectory {
    fs::path path = fs::temp_directory_path() /
                    ("naim-self-update-pull-" + std::to_string(getpid()));
    TempDirectory() { fs::create_directories(path); }
    ~TempDirectory() {
      std::error_code error;
      fs::remove_all(path, error);
    }
  } directory;

  const auto fake_docker = directory.path / "fake-docker";
  std::ofstream(fake_docker) << R"shell(#!/bin/sh
folder=$(dirname "$0")
printf '%s\n' "$@" >> "$folder/docker-calls"
if [ "$1" = --config ]; then
  shift 2
fi
if [ "$1" = image ] && [ "$2" = inspect ]; then
  exit 0
fi
if [ "$1" != pull ]; then
  exit 9
fi
cat "$folder/pull-output"
exit "$(cat "$folder/pull-status")"
)shell";
  const auto docker = "sh " + naim::hostd::HostdCommandSupport().ShellQuote(fake_docker.string());
  const auto calls_path = directory.path / "docker-calls";
  const auto arrange_pull = [&](const std::string& output, int status = 0) {
    std::ofstream(calls_path).close();
    std::ofstream(directory.path / "pull-output") << output;
    std::ofstream(directory.path / "pull-status") << status << '\n';
  };
  const auto calls = [&] {
    std::ifstream input(calls_path);
    return std::string{std::istreambuf_iterator<char>(input), {}};
  };

  const std::string repo = "registry.test:5000/naim/naim-cli";
  const std::string digest = "sha256:" + std::string(64, 'a');
  const std::string different_digest = "sha256:" + std::string(64, 'b');
  const std::string good_output = "Digest: " + digest + "\nStatus: Image is up to date\n";
  const naim::hostd::HostdSelfUpdateSupport support;
  naim::hostd::HostdSelfUpdateRequest request;
  request.program = "naim-cli";
  request.hostd_root = directory.path;
  request.compose_file = directory.path / "docker-compose.yml";
  std::ofstream(request.compose_file)
      << "services:\n  naim-hostd:\n    image: " << repo << ":old\n";

  arrange_pull(good_output);
  request.image = repo + "-vulkan:next";
  const auto pinned = support.PullUpdateImage(request, docker);
  Expect(pinned == repo + "-vulkan@" + digest,
         "an update tag should resolve to the pulled digest in the same project");
  Expect(calls() == "pull\n" + request.image + "\n",
         "a tag must be pulled even if the image is present locally");

  const auto tag = request.image;
  request.image = pinned;
  const auto plan = support.BuildPlan(request);
  Expect(Contains(plan.launch_command, pinned) && Contains(plan.script_content, pinned) &&
             !Contains(plan.launch_command, tag) && !Contains(plan.script_content, tag),
         "the helper and replacement service must use the same registry digest");

  arrange_pull(good_output);
  request.image = repo + "@" + digest;
  request.registry_config_available = true;
  request.registry_config_dir = directory.path / "registry config";
  fs::create_directory(request.registry_config_dir);
  Expect(support.PullUpdateImage(request, docker) == request.image,
         "a matching pulled digest should preserve the pinned update image");
  Expect(calls() == "--config\n" + request.registry_config_dir.string() + "\npull\n" +
                        request.image + "\n",
         "a pinned image must be pulled with the supplied registry config");

  request.registry_config_available = false;
  const auto expect_rejection = [&](const std::string& image, const std::string& output,
                                    int status, bool pulled, const std::string& reason) {
    arrange_pull(output, status);
    request.image = image;
    bool rejected = false;
    try {
      (void)support.PullUpdateImage(request, docker);
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    Expect(rejected, "the updater must reject " + reason);
    Expect(calls() == (pulled ? "pull\n" + request.image + "\n" : std::string{}),
           "unexpected Docker commands while checking " + reason);
  };

  expect_rejection("other.test:5000/naim/naim-cli:next", good_output, 0, false,
                   "an update from a different registry");
  expect_rejection("registry.test:5001/naim/naim-cli:next", good_output, 0, false,
                   "an update from a different registry port");
  expect_rejection("registry.test:5000/other/naim-cli:next", good_output, 0, false,
                   "an update from a different project");
  expect_rejection(repo + "@" + digest, "Digest: " + different_digest + "\n", 0, true,
                   "a pull digest that differs from the requested digest");
  expect_rejection(repo + ":next", "Status: Image is up to date\n", 0, true,
                   "a tagged update with a missing digest");
  expect_rejection(repo + ":next", "Digest: sha256:" + std::string(64, 'G') + "\n", 0, true,
                   "a tagged update with a malformed digest");
  expect_rejection(repo + ":next", good_output, 1, true,
                   "a failed pull that returned a digest");
}

}  // namespace

int hostd_self_update_support_tests() {
  using naim::hostd::HostdSelfUpdateRequest;
  using naim::hostd::HostdSelfUpdateSupport;

  HostdSelfUpdateSupport support;
  const auto plan = support.BuildPlan(
    HostdSelfUpdateRequest{
      "release/ABC@1234567890",
      "Storage 1",
      "hostd",
      "localhost:5000/naim/hostd@sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "/opt/naim/hostd",
      "/opt/naim/hostd/docker-compose.yml",
      "/opt/naim/hostd/install-state/registry-docker",
      "/opt/naim/hostd/install-state/hostd-self-update.sh",
      "/opt/naim/hostd/logs/hostd-self-update-release.log",
      "112",
      true,
    });

  Expect(
    plan.helper_container_name == "naim-hostd-self-update-storage-1-release-abc-1234567890",
    "helper container name should be deterministic and docker-safe");
  Expect(
    Contains(plan.script_content, "export DOCKER_CONFIG='/opt/naim/hostd/install-state/registry-docker'"),
    "script should export registry config when available");
  Expect(
    Contains(plan.script_content,
             "docker image inspect 'localhost:5000/naim/hostd@sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'"
             " >/dev/null 2>&1 || docker compose -f '/opt/naim/hostd/docker-compose.yml' pull naim-hostd"),
    "script should pull the hostd service image only when it is missing");
  Expect(
    Contains(
      plan.script_content,
      "docker compose -f '/opt/naim/hostd/docker-compose.yml' up -d --remove-orphans --force-recreate naim-hostd"),
    "script should force-recreate and start naim-hostd");
  Expect(
    !Contains(plan.launch_command, "nohup"),
    "launcher must not keep the updater inside the old hostd container");
  Expect(
    Contains(
      plan.launch_command,
      " run --rm --detach --privileged --name 'naim-hostd-self-update-storage-1-release-abc-1234567890' "),
    "launcher should start a detached helper container");
  Expect(
    Contains(plan.launch_command, "--privileged"),
    "launcher should be privileged so Docker socket access works under host userns policies");
  Expect(
    Contains(plan.launch_command, "-v '/var/run/docker.sock:/var/run/docker.sock'"),
    "launcher should mount docker socket into helper");
  Expect(
    Contains(plan.launch_command, "-v '/opt/naim/hostd:/opt/naim/hostd'"),
    "launcher should mount hostd root into helper");
  Expect(
    Contains(plan.launch_command, "--entrypoint '/usr/bin/env'"),
    "launcher should bypass the hostd image default entrypoint");
  Expect(
    Contains(plan.launch_command, "--user 0:0"),
    "launcher should run as root so it can access the mounted docker socket");
  Expect(
    Contains(plan.launch_command, "--group-add '112'"),
    "launcher should include the docker socket group when it is known");
  Expect(
    Contains(plan.launch_command, "bash -lc 'bash '\"'\"'/opt/naim/hostd/install-state/hostd-self-update.sh'\"'\"' >>'\"'\"'/opt/naim/hostd/logs/hostd-self-update-release.log'\"'\"' 2>&1'"),
    "launcher should write helper script output to the hostd log path");

  const auto external_plan = support.BuildPlan(
    HostdSelfUpdateRequest{
      "abc",
      "buildhost",
      "hostd",
      "localhost:5000/naim/hostd:abc",
      "/opt/naim/hostd",
      "/etc/naim/hostd/docker-compose.yml",
      "/run/naim/registry",
      "/opt/naim/hostd/install-state/hostd-self-update.sh",
      "/opt/naim/hostd/logs/hostd-self-update-abc.log",
      "",
      true,
    });
  Expect(
    Contains(external_plan.launch_command, "-v '/etc/naim/hostd:/etc/naim/hostd'"),
    "launcher should mount an external compose parent directory");
  Expect(
    Contains(external_plan.launch_command, "-v '/run/naim/registry:/run/naim/registry:ro'"),
    "launcher should mount an external registry config directory read-only");

  std::cout << "ok: hostd-self-update-helper-container-plan" << '\n';

  TestComposeFileChange();
  TestPullUpdateImage();
  std::cout << "ok: hostd-self-update-pull-image" << '\n';
  return 0;
}
