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
       {"registry.example.org/naim/naim-cli:old", "registry.example:5000/a/b/naim-cli:old",
        "naim-cli", "registry.example.org/naim/naim-cli-vulkan"}) {
    for (const auto& version : {std::string(), digest}) {
      const auto current = image.ends_with(":old") ? image : image + version;
      const auto changed =
          UpdateComposeFile(file(current), "naim-cli", "registry.example.org/naim/naim-cli" + digest);
      Expect(changed == file("registry.example.org/naim/naim-cli" + digest),
             "the image " + current + " does not change correctly");
    }
  }
  Expect(UpdateComposeFile(file("registry.example.org/naim/hostd-vulkan:old"), "hostd", "x/hostd:new") ==
             file("x/hostd:new"),
         "the hostd of another backend does not change correctly");
  Expect(!UpdateComposeFile(file("registry.example.org/naim/hostd:old"), "naim-cli", "x/naim-cli:new"),
         "the image of another program is accepted");
  Expect(!UpdateComposeFile(file("registry.example.org/naim/my-naim-cli:old"), "naim-cli", "x/naim-cli:1"),
         "an image with a similar name is accepted");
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
      "registry.example.org/naim/hostd@sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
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
             "docker image inspect 'registry.example.org/naim/hostd@sha256:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'"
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
      "registry.example.org/naim/hostd:abc",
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
  return 0;
}
