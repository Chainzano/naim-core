#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_compose_runtime_support.h"
#include "naim/host/app/hostd_knowledge_vault_command_support.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

#if !defined(_WIN32)
void CheckLocalImageAcquisition() {
  char pattern[] = "/tmp/naim-image-acquisition-XXXXXX";
  const auto created = ::mkdtemp(pattern);
  Expect(created != nullptr, "Cannot create the private image fixture");
  struct Scratch {
    std::filesystem::path root;
    ~Scratch() {
      std::error_code ignored;
      std::filesystem::remove_all(root, ignored);
    }
  } scratch{created};
  const naim::hostd::HostdCommandSupport support;
  const auto command = scratch.root / "docker";
  const auto present = scratch.root / "present";
  const auto pulled = scratch.root / "pull-ok";
  const auto log = scratch.root / "calls";
  const auto sentinel = scratch.root / "must-not-exist";
  {
    std::ofstream script(command);
    script << "#!/bin/sh\n"
           << "printf '%s\\n' \"$*\" >> " << support.ShellQuote(log.string())
           << "\n"
           << "if [ \"$1\" = image ]; then test -f "
           << support.ShellQuote(present.string()) << "; exit $?; fi\n"
           << "if [ \"$1\" = pull ]; then test -f "
           << support.ShellQuote(pulled.string()) << "; exit $?; fi\n"
           << "exit 91\n";
  }
  std::filesystem::permissions(command, std::filesystem::perms::owner_all);
  const auto docker = support.ShellQuote(command.string());
  const auto calls = [&] {
    std::ifstream input(log);
    return std::string(std::istreambuf_iterator<char>(input), {});
  };
  std::ofstream(present) << "local";
  Expect(support.EnsureDockerImage(docker, "sha256:local-only") &&
             calls() == "image inspect sha256:local-only\n",
         "A local-only image unexpectedly required a registry pull");
  std::filesystem::remove(present);
  std::filesystem::remove(log);
  std::ofstream(pulled) << "available";
  Expect(support.EnsureDockerImage(docker,
                                   "registry.example/runtime@sha256:fixture") &&
             calls() ==
                 "image inspect registry.example/runtime@sha256:fixture\npull "
                 "registry.example/runtime@sha256:fixture\n",
         "A missing image did not use the requested registry source");
  std::filesystem::remove(pulled);
  std::filesystem::remove(log);
  Expect(!support.EnsureDockerImage(docker, "missing:offline") &&
             calls() == "image inspect missing:offline\npull missing:offline\n",
         "Failed image acquisition was reported as ready");
  std::ofstream(present) << "local";
  const auto literal = "literal'; touch " + sentinel.string() + "; #";
  Expect(support.EnsureDockerImage(docker, literal) &&
             !std::filesystem::exists(sentinel),
         "An image reference escaped its Docker argument");
  std::cout
      << "ok: hostd-image-acquisition-local-offline-and-literal-reference\n";
}
#endif

}  // namespace

int hostd_command_support_tests() {
#if !defined(_WIN32)
  CheckLocalImageAcquisition();
#endif
  const naim::hostd::HostdCommandSupport support;
  Expect(support.Trim("  hello \n") == "hello", "Trim should strip outer whitespace");
  Expect(
    support.ShellQuote("a'b") == "'a'\"'\"'b'",
    "ShellQuote should escape single quotes");
  const naim::hostd::HostdKnowledgeVaultCommandSupport kv_support;
  Expect(
      kv_support.StorePath("/mnt/storage/knowledge-vault/kv_default") ==
          "/mnt/storage/knowledge-vault/kv_default/store",
      "knowledge vault inspection should target the RocksDB store directory");
  const std::string kv_run_command = kv_support.BuildRunCommand(
      support, "docker", "naim-knowledge-vault-kv_default", "127.0.0.1", 18200,
      "/mnt/storage/knowledge-vault/kv_default", "kv_default", "store01",
      "/etc/naim/knowledge-vault/active/token",
      "registry.example.org/naim/knowledge-runtime:test", "256", "local", "20m", "5",
      "true");
  Expect(kv_run_command.find("/etc/naim/knowledge-vault/active/token:/run/"
                             "secrets/naim-knowledge-service-token:ro") !=
                 std::string::npos &&
             kv_run_command.find("NAIM_KNOWLEDGE_SERVICE_TOKEN_FILE=/run/"
                                 "secrets/naim-knowledge-service-token") !=
                 std::string::npos,
         "knowledge runtime must mount the operator key read-only and receive "
         "only its container path");
  for (const auto& invalid_key : {std::string{}, std::string("relative-key"),
                                  std::string("/unsafe:key")}) {
    bool rejected = false;
    try {
      (void)kv_support.BuildRunCommand(support, "docker", "kv", "127.0.0.1",
                                       18200, "/data/kv", "kv_default", "node",
                                       invalid_key, "image");
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    Expect(rejected,
           "an invalid key mount must fail before runtime replacement");
  }
  Expect(
      kv_run_command.find("--ulimit nofile=65535:65535") != std::string::npos,
      "knowledge vault container should raise the nofile limit");
  Expect(
      kv_run_command.find("NAIM_KNOWLEDGE_ROCKSDB_MAX_OPEN_FILES=256") !=
          std::string::npos,
      "knowledge vault container should cap RocksDB open files");
  Expect(
      kv_run_command.find("MALLOC_ARENA_MAX=4") != std::string::npos &&
          kv_run_command.find("MALLOC_TRIM_THRESHOLD_=131072") !=
              std::string::npos,
      "knowledge vault container should bound allocator retention");
  Expect(
      kv_run_command.find("--log-driver 'local'") != std::string::npos &&
          kv_run_command.find("--log-opt 'max-size=20m'") != std::string::npos &&
          kv_run_command.find("--log-opt 'max-file=5'") != std::string::npos &&
          kv_run_command.find("--log-opt 'compress=true'") != std::string::npos,
      "knowledge vault container should apply configured bounded logging");
  Expect(
      kv_run_command.find("127.0.0.1:18200:18200") != std::string::npos &&
          kv_run_command.find("0.0.0.0:18200:18200") == std::string::npos,
      "knowledge vault host publication should honor the canonical loopback endpoint");
  const std::string archive_run_command = kv_support.BuildRunCommand(
      support, "docker", "naim-knowledge-vault-kv_sentinel_history",
      "127.0.0.1", 18201, "/mnt/storage/knowledge-vault/kv_sentinel_history",
      "kv_sentinel_history", "store01",
      "/etc/naim/knowledge-vault/active/token",
      "registry.example.org/naim/knowledge-runtime:test", "256", "", "", "", "", "4",
      "131072", true);
  Expect(archive_run_command.find("NAIM_KNOWLEDGE_READ_ONLY=1") != std::string::npos &&
             archive_run_command.find("/naim/knowledge:ro") != std::string::npos &&
             archive_run_command.find("NAIM_KNOWLEDGE_STATUS_PATH=/tmp/") !=
                 std::string::npos,
         "archive container must use a read-only data mount and a separate status path");
  Expect(archive_run_command.find(
             "kv_sentinel_history.index-links:/naim/derived") !=
                 std::string::npos &&
             archive_run_command.find(
                 "NAIM_KNOWLEDGE_INDEX_LINKS_PATH=/naim/derived/index-links") !=
                 std::string::npos &&
             kv_run_command.find("/naim/derived") == std::string::npos,
         "only archive containers need a separate writable derived cache");
  bool rejected_public_archive = false;
  try {
    (void)kv_support.BuildRunCommand(
        support, "docker", "naim-knowledge-vault-kv_sentinel_history",
        "10.102.0.4", 18201, "/mnt/storage/knowledge-vault/kv_sentinel_history",
        "kv_sentinel_history", "store01",
        "/etc/naim/knowledge-vault/active/token",
        "registry.example.org/naim/knowledge-runtime:test", "256", "", "", "", "", "4",
        "131072", true);
  } catch (const std::invalid_argument&) {
    rejected_public_archive = true;
  }
  Expect(rejected_public_archive,
         "archive container must not publish a direct network listener");
  const std::string private_run_command = kv_support.BuildRunCommand(
      support, "docker", "naim-knowledge-vault-kv_default", "10.102.0.4", 18200,
      "/mnt/storage/knowledge-vault/kv_default", "kv_default", "store01",
      "/etc/naim/knowledge-vault/active/token",
      "registry.example.org/naim/knowledge-runtime:test", "256", "", "", "", "", "4",
      "131072", false, {"10.101.23.2"});
  Expect(private_run_command.find("10.102.0.4:18200:18200") != std::string::npos &&
             private_run_command.find("10.101.23.2:18200:18200") != std::string::npos,
         "knowledge vault should publish on both overlay and direct WireGuard addresses");
  bool rejected_invalid_allocator_limit = false;
  try {
    kv_support.BuildRunCommand(
        support, "docker", "naim-knowledge-vault-kv_default", "127.0.0.1",
        18200, "/mnt/storage/knowledge-vault/kv_default", "kv_default",
        "store01", "/etc/naim/knowledge-vault/active/token",
        "registry.example.org/naim/knowledge-runtime:test", "256", "local", "20m", "5",
        "true", "unbounded", "131072");
  } catch (const std::runtime_error&) {
    rejected_invalid_allocator_limit = true;
  }
  Expect(
      rejected_invalid_allocator_limit,
      "knowledge vault container should reject an invalid allocator limit");
  const auto compose_up =
      naim::hostd::HostdComposeRuntimeSupport::EffectiveComposeSubcommand("up -d");
  Expect(naim::hostd::HostdComposeRuntimeSupport::EffectiveComposeSubcommand("down") ==
             "down --remove-orphans",
         "stopping a recovered empty plan must remove containers in that project");
  Expect(compose_up == "up -d --remove-orphans",
         "ordinary plane compose should preserve unchanged healthy services");
  Expect(compose_up.find("--force-recreate") == std::string::npos,
         "ordinary plane compose must not force-recreate every service");
  Expect(naim::hostd::HostdComposeRuntimeSupport::ComposeContainerName(
             "alpha", "buildhost", "skill-runner-alpha") == "naim-alpha-buildhost-skill-runner-alpha-1",
         "the cgroup helper must get the compose container of the skill runner");
  std::cout << "ok: hostd-command-support-trim\n";
  std::cout << "ok: hostd-command-support-shell-quote\n";
  std::cout << "ok: hostd-knowledge-vault-run-command-limits\n";
  std::cout << "ok: hostd-knowledge-vault-inspect-store-path\n";
  std::cout << "ok: hostd-compose-up-preserves-unchanged-services\n";
  return 0;
}
