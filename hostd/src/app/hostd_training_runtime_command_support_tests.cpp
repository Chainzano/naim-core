#include "naim/host/app/hostd_training_progress_support.h"
#include "naim/host/app/hostd_training_work_support.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_training_group_support.h"
#include "naim/host/app/hostd_training_runtime_command_support.h"
#include "naim/host/state_apply/hostd_training_credentials.h"
#include "naim/host/state_apply/hostd_training_paths.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

fs::path MakeTempRoot() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  auto path = fs::temp_directory_path() /
              ("naim-hostd-training-runtime-command-tests-" + std::to_string(now));
  std::error_code error;
  fs::remove_all(path, error);
  fs::create_directories(path);
  return path;
}

bool Contains(const std::string& value, const std::string& fragment) {
  return value.find(fragment) != std::string::npos;
}

#if defined(__linux__)
void TestTrainingGroup(const json &payload, const fs::path &root,
                       const naim::hostd::HostdCommandSupport &commands) {
  using naim::hostd::HostdTrainingRuntimeCommandSupport;
  using naim::hostd::TrainingGroupsEnabled;
  using naim::hostd::TrainingGroupsTlsEnabled;
  const auto profiles = root / "group-profiles";
  const auto make_profile = [&](const std::string &node) {
    const auto path = profiles / node;
    fs::create_directories(path);
    for (const auto *name : {"identity.pem", "key.pem", "peer.pem"})
      std::ofstream(path / name) << "fixture";
    fs::permissions(path / "key.pem", fs::perms::owner_read);
    std::ofstream(path / "endpoint.json") << R"({"host":"192.0.2.3"})";
    return path;
  };
  const auto primary = make_profile("primary");
  const auto peer = make_profile("peer");
  const auto third = make_profile("third");
  const std::string runtime = "registry.example/naim/training@sha256:" + std::string(64, 'a');
  const std::string executor = "registry.example/naim/executors@sha256:" + std::string(64, 'b');
  setenv("NAIM_TRAINING_IMAGE", runtime.c_str(), 1);
  unsetenv("NAIM_TRAINING_GROUP_EXECUTOR_IMAGES");
  unsetenv("NAIM_LORA_PROFILES");
  Expect(TrainingGroupsEnabled() && !TrainingGroupsTlsEnabled(),
         "local group capability must not depend on TLS profiles");
  setenv("NAIM_LORA_PROFILES", profiles.c_str(), 1);
  Expect(TrainingGroupsTlsEnabled(), "the local TLS profile root must enable group TLS");

  auto job = payload;
  job["node_name"] = "primary";
  job["method"] = "sft_lora";
  job["runner_profile"] = "hf-trl-sft";
  job["training_image"] = "controller-requested:untrusted";
  job["training_config"] = {{"gpu_ids", {"GPU-a", "GPU-b"}},
                            {"gpu_lease_id", "test-lease"}};
  job["gpu_lease_deadline_monotonic_ms"] = 123456;
  job["gpu_lease_boot_id"] = "fixture";
  job["training_group"] = {
      {"id", "train-test:1"}, {"mode", "joint"}, {"node_index", 0}, {"rank_offset", 0},
      {"world_size", 5},
      {"workers", json::array({{{"node_name", "primary"}, {"gpu_ids", {"0", "1"}}},
                               {{"node_name", "peer"}, {"gpu_ids", {"0", "1"}}},
                               {{"node_name", "third"}, {"gpu_ids", {"0"}}}})}};
  const auto launch = [&](const json &input,
                          const std::vector<unsigned int> &minors = {}) {
    return HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
        commands, input, root / "job.json",
        HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(input), false, false, minors);
  };
  const auto reject = [&](const json &input, const std::string &message) {
    try {
      (void)launch(input);
    } catch (const std::exception &) {
      return;
    }
    throw std::runtime_error(message);
  };

  const auto leader_command = launch(job);
  Expect(Contains(leader_command, "192.0.2.3:39548:39548/tcp") &&
             Contains(leader_command, "192.0.2.3:39549:39549/tcp") &&
             Contains(leader_command, "192.0.2.3:39550:39550/tcp") &&
             !Contains(leader_command, ":39547:") &&
             !Contains(leader_command, "/run/naim/group/primary/") &&
             Contains(leader_command, "/run/naim/group/peer/key.pem:ro") &&
             Contains(leader_command, "/run/naim/group/third/key.pem:ro"),
         "the primary must publish each remote rank and keep local ranks private");
  Expect(Contains(leader_command, " --pull=never") && Contains(leader_command, runtime) &&
             !Contains(leader_command, "controller-requested:untrusted") &&
             Contains(leader_command, "python3 /runtime/training/lease_watchdog.py") &&
             Contains(leader_command, " -- python3 /runtime/training/runner.py") &&
             !Contains(leader_command, "torchrun"),
         "groups must use the installed image and keep the normal hard lease deadline");

  auto secondary = job;
  secondary["node_name"] = "peer";
  secondary["training_group"]["node_index"] = 1;
  secondary["training_group"]["rank_offset"] = 2;
  secondary["training_gpu_backend"] = "rocm";
  secondary["training_config"]["gpu_ids"] = {"/dev/dri/renderD128", "/dev/dri/renderD130"};
  const auto worker_command = launch(secondary, {128, 130});
  Expect(!Contains(worker_command, " --publish ") &&
             Contains(worker_command, "/run/naim/group/primary/key.pem:ro") &&
             !Contains(worker_command, "/run/naim/group/third/") &&
             Contains(worker_command, "/dev/dri/renderD130:/dev/dri/renderD130:rw"),
         "the peer must receive only the primary profile and its admitted AMD devices");

  auto independent = job;
  independent["training_group"]["mode"] = "independent";
  unsetenv("NAIM_LORA_PROFILES");
  const auto independent_command = launch(independent);
  auto local = job;
  local["training_group"]["workers"] =
      json::array({job.at("training_group").at("workers").front()});
  local["training_group"]["world_size"] = 2;
  const auto local_command = launch(local);
  for (const auto &command : {independent_command, local_command})
    Expect(Contains(command, " --network none") && !Contains(command, " --publish ") &&
               !Contains(command, "/run/naim/group/") && !Contains(command, "torchrun"),
           "independent and local groups must not use a network or TLS profiles");
  reject(job, "joint groups with remote ranks require the local TLS profile root");
  setenv("NAIM_LORA_PROFILES", profiles.c_str(), 1);

  auto invalid = job;
  invalid["training_group"]["rank_offset"] = 1;
  reject(invalid, "the supplied rank offset must match the preceding workers");
  invalid = job;
  invalid["training_group"]["world_size"] = 4;
  reject(invalid, "the supplied world size must include each listed device");
  invalid = job;
  invalid["training_group"]["node_index"] = 1;
  reject(invalid, "the actual node must match its group index");
  invalid = job;
  invalid["training_config"]["gpu_ids"] = {"GPU-a"};
  reject(invalid, "the group cannot launch with a partial allocation");
  invalid = job;
  invalid["training_group"]["workers"][2]["node_name"] = "peer";
  reject(invalid, "the same node must not occur twice");
  invalid = job;
  invalid["training_group"]["workers"][2]["node_name"] = "../third";
  reject(invalid, "a group node must not select a profile outside the configured root");
  invalid = job;
  invalid["training_config"]["trust_remote_code"] = true;
  reject(invalid, "groups must not permit execution of remote model code");
  invalid = job;
  invalid["lora_group"] = json::object();
  reject(invalid, "a group must not use the legacy LoRA peer placement");
  invalid = job;
  invalid["training_config"]["lora_peer_node"] = "old";
  reject(invalid, "group configuration must not retain an old LoRA peer");

  std::ofstream(third / "endpoint.json") << R"({"host":"192.0.2.9"})";
  reject(job, "the primary must use the same LAN address for every remote rank");
  std::ofstream(third / "endpoint.json") << R"({"host":"0.0.0.0"})";
  reject(job, "group TCP publishes must not listen on every host interface");
  std::ofstream(third / "endpoint.json") << R"({"host":"192.0.2.3"})";
  fs::permissions(peer / "key.pem", fs::perms::group_read, fs::perm_options::add);
  reject(job, "a group private key must not be group-readable");
  fs::permissions(peer / "key.pem", fs::perms::owner_read);
  fs::remove(peer / "key.pem");
  fs::create_symlink(primary / "key.pem", peer / "key.pem");
  reject(job, "a group private key must not be a symlink");

  auto registered = independent;
  registered["runner_profile"] = "naim-executor";
  registered["training_config"]["executor_manifest"] = {{"image", executor}};
  reject(registered, "a registered executor image must be allowed locally");
  const auto allowlist = executor + "\n" + runtime;
  setenv("NAIM_TRAINING_GROUP_EXECUTOR_IMAGES", allowlist.c_str(), 1);
  const auto executor_command = launch(registered);
  Expect(Contains(executor_command, executor) && !Contains(executor_command, runtime) &&
             Contains(executor_command, " --network none"),
         "independent registered executors must use their exact allowed digest");
  registered["training_config"]["executor_manifest"]["image"] =
      "registry.example/naim/executors:mutable";
  reject(registered, "a tag alone is not permitted for a group executor");
  unsetenv("NAIM_TRAINING_GROUP_EXECUTOR_IMAGES");
  unsetenv("NAIM_LORA_PROFILES");
  unsetenv("NAIM_TRAINING_IMAGE");
  Expect(!TrainingGroupsEnabled(), "the group capability must require an installed image selection");
}
#endif

}  // namespace

int hostd_training_runtime_command_support_tests() {
  using naim::hostd::HostdTrainingRuntimeCommandSupport;
  using naim::hostd::TrainingAssignmentActivity;
  Expect(TrainingAssignmentActivity::Active().empty(),
         "stale CPU work survived task completion");
  {
    TrainingAssignmentActivity outer(41);
    {
      TrainingAssignmentActivity inner(41);
      TrainingAssignmentActivity other(42);
      Expect(TrainingAssignmentActivity::Active() == std::set<int>({41, 42}),
             "CPU work did not remain renewable without a container");
    }
    Expect(TrainingAssignmentActivity::Active() == std::set<int>({41}),
           "a nested finalizer released its active parent publication");
  }
  Expect(TrainingAssignmentActivity::Active().empty(),
         "finished CPU work retained an assignment lease");

  for (const auto *query : {"GPU-a, [N/A], NVIDIA GB10", "GPU-a, N/A, NVIDIA GB10"})
    Expect(HostdTrainingRuntimeCommandSupport::UsesSharedGpuMemory(query),
           "a GB10 memory query did not select the system RAM safety check");
  for (const auto *query : {"GPU-a, 0, NVIDIA GB10", "GPU-a, [N/A], NVIDIA RTX",
                            "GPU-a, 24000, NVIDIA RTX", "[N/A] NVIDIA GB10"})
    Expect(!HostdTrainingRuntimeCommandSupport::UsesSharedGpuMemory(query),
           "discrete, malformed or measured memory bypassed the GPU memory check");
  const fs::path root = MakeTempRoot();
  const fs::path model_dir = root / "models" / "tiny";
  const fs::path dataset_dir = root / "datasets";
  const fs::path dataset_path = dataset_dir / "train.jsonl";
  const fs::path output_root = root / "outputs" / "train-a";
  fs::create_directories(model_dir);
  fs::create_directories(dataset_dir);
  fs::create_directories(output_root);
  {
    std::ofstream out(dataset_path);
    out << "{\"text\":\"hello\"}\n";
  }

  const json payload{
      {"job_id", "train-test"},
      {"base_model_path", model_dir.string()},
      {"dataset_source", dataset_path.string()},
      {"output_root", output_root.string()},
      {"adapter_artifact_path", (output_root / "adapter").string()},
      {"_training_path_context",
       {{"storage_root", root.string()},
        {"state_root", (root / "private-state").string()},
        {"private_key_path", (root / "fixture.key").string()}}},
      {"training_config", json{{"dry_run", true}}},
  };
  const naim::hostd::HostdCommandSupport command_support;
  const std::string image = "registry.example/naim/training-runtime:test";
#if defined(__linux__)
  {
    const auto profiles = root / "profiles";
    const auto profile = profiles / "peer";
    fs::create_directories(profile);
    for (const auto *name : {"identity.pem", "key.pem", "peer.pem"})
      std::ofstream(profile / name) << "fixture";
    fs::permissions(profile / "key.pem", fs::perms::owner_read);
    std::ofstream(profile / "endpoint.json") << R"({"host":"192.0.2.3"})";
    setenv("NAIM_LORA_PROFILES", profiles.c_str(), 1);
    setenv("NAIM_TRAINING_IMAGE", image.c_str(), 1);
    auto pair = payload;
    pair["method"] = "sft_lora";
    pair["runner_profile"] = "hf-trl-sft";
    pair["node_name"] = "primary";
    pair["training_config"] = {{"gpu_ids", json::array({"0"})}};
    pair["training_image"] = "untrusted";
    pair["lora_group"] = {{"id", "train-test:1"}, {"rank", 0}, {"world_size", 2},
                           {"primary_node", "primary"}, {"peer_node", "peer"}};
    const auto launch = [&] {
      return HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, pair, output_root / "job.json",
          HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(pair));
    };
    const auto cmd = launch();
    Expect(Contains(cmd, "192.0.2.3:39546:39546/tcp") &&
               Contains(cmd, "/run/naim/lora/key.pem:ro") && Contains(cmd, image) &&
               !Contains(cmd, "untrusted") && !Contains(cmd, "torchrun"),
           "primary must use one trusted image and an explicit LAN endpoint");
    auto rejected = [&] {
      try {
        (void)launch();
        return false;
      } catch (const std::runtime_error &) {
        return true;
      }
    };
    fs::permissions(profile / "key.pem", fs::perms::group_read, fs::perm_options::add);
    Expect(rejected(), "a shared private key must be rejected");
    fs::permissions(profile / "key.pem", fs::perms::owner_read);
    pair["lora_group"]["peer_node"] = "../peer";
    Expect(rejected(), "profile selection must use a single node name");
    pair["lora_group"]["peer_node"] = "peer";
    pair["lora_group"]["rank"] = 1;
    Expect(rejected(), "a peer must run on its assigned node");
    pair["node_name"] = "peer";
    fs::rename(profile, profiles / "primary");
    Expect(!Contains(launch(), "--publish"), "a peer must not expose a server port");
    unsetenv("NAIM_LORA_PROFILES");
    unsetenv("NAIM_TRAINING_IMAGE");
    Expect(rejected(), "missing profile must fail closed");
  }
  TestTrainingGroup(payload, root, command_support);
#endif
  Expect(
      naim::hostd::HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(
          json{{"training_image", image}}) == image,
      "training image payload override should win");
  setenv("NAIM_TRAINING_IMAGE", "registry.example/naim/training-runtime:env", 1);
  Expect(
      naim::hostd::HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(json::object()) ==
          "registry.example/naim/training-runtime:env",
      "training image env override should be used");
  unsetenv("NAIM_TRAINING_IMAGE");
  Expect(
      naim::hostd::HostdTrainingRuntimeCommandSupport::ResolveTrainingImage(json::object()) ==
          "naim/training-runtime:dev",
      "training image should fall back to dev image");
  const std::string command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, payload, output_root / "training-job.json", image);

  auto bounded=payload;bounded["training_config"]["workflow_deadline_seconds"]=60;
  const auto bounded_command=naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(command_support,bounded,output_root/"training-job.json",image);
  Expect(Contains(bounded_command,"timeout --signal=TERM --kill-after=5s 55s"),"workflow deadline must include a hard process limit");
  auto leased = payload;
  leased["gpu_lease_deadline_monotonic_ms"] = 123456;
  leased["gpu_lease_boot_id"] = "fixture";
  const auto leased_command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, leased, output_root / "training-job.json", image);
  Expect(Contains(leased_command,
                  "python3 /runtime/training/lease_watchdog.py --job-file "),
         "a leased container must start its independent watchdog before the "
         "runner");
  Expect(!Contains(leased_command, " timeout "),
         "a relative timeout must not replace the original lease deadline");
  Expect(Contains(command, " run --detach"),
         "training command should run a supervised container");
  Expect(Contains(command, "--name " + command_support.ShellQuote(
             naim::hostd::HostdTrainingRuntimeCommandSupport::ContainerName(payload))),
         "container launch and redelivery must use the same deterministic name");
  Expect(Contains(command, "NAIM_TRAINING_JOB_ID=train-test"), "training command should pass job id");
  const auto verification_root = output_root.parent_path() / "verification-cache";
  Expect(fs::is_directory(verification_root) &&
             Contains(command, verification_root.string() + ":" + verification_root.string() + ":rw") &&
             Contains(command, "NAIM_TRAINING_VERIFICATION_ROOT=" + verification_root.string()),
         "all training actions need the shared writable verification cache");
  Expect(
      Contains(command, "NAIM_TRAINING_OUTPUT_ROOT=" + output_root.string()),
      "training command should pass output root");
  Expect(Contains(command, model_dir.string() + ":" + model_dir.string() + ":ro"),
         "training command should mount model directory read-only");
  Expect(Contains(command, dataset_dir.string() + ":" + dataset_dir.string() + ":ro"),
         "training command should mount dataset directory read-only");
  Expect(Contains(command, output_root.string() + ":" + output_root.string() + ":rw"),
         "training command should mount output root writable");
  Expect(Contains(command, image), "training command should use selected runtime image");
  const auto key = naim::GenerateSigningKeypair();
  const auto key_file = root / "fixture.key";
  std::ofstream(key_file) << key.private_key_base64;
  const auto envelope = naim::SealForSigningPublicKeyBase64(
      json{{"id", "profile"},
           {"credentials", {{"token", "private-fixture-canary"}}}}
          .dump(),
      key.public_key_base64);
  const auto private_file = naim::hostd::WriteTrainingCredentialFile(
      envelope, key_file.string(), (root / "private-state").string(), 7);
  Expect((fs::status(private_file).permissions() &
          (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none,
         "source credentials have public filesystem permissions");
  auto authenticated = payload;
  authenticated["assignment_id"] = 7;
  authenticated["training_credentials_file"] = private_file.string();
  const auto credential_command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, authenticated, output_root / "job.json", image);
  Expect(Contains(credential_command,
                  private_file.string() +
                      ":/run/naim/training-credentials.json:ro") &&
             !Contains(credential_command,
                       private_file.parent_path().string() + ":" +
                           private_file.parent_path().string()) &&
             !Contains(credential_command, "private-fixture-canary"),
         "credentials were exposed in the command or its directory mount");
  const auto reject_command = [&](const json &unsafe,
                                  const std::string &reason) {
    bool rejected = false;
    try {
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, unsafe, output_root / "job.json", image);
    } catch (const std::runtime_error &) {
      rejected = true;
    }
    Expect(rejected, reason);
  };
  auto rocm = payload;
  rocm["training_gpu_backend"] = "rocm";
  rocm["training_config"] = {{"gpu_ids", json::array({"2"})}};
  rocm["_rocm_render_device"] = "/dev/dri/renderD128";
  reject_command(rocm, "ROCm needs a render minor from local device admission");
  const auto rocm_launch = HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, rocm, output_root / "job.json", image, false, false, {137});
  Expect(Contains(rocm_launch, " --runtime=runc ") &&
             Contains(rocm_launch, " --device /dev/kfd:/dev/kfd:rw") &&
             Contains(rocm_launch, "/dev/dri/renderD137:/dev/dri/renderD137:rw") &&
             Contains(rocm_launch, "naim.training.gpu_ids=2") &&
             !Contains(rocm_launch, " --gpus ") &&
             !Contains(rocm_launch, " --privileged") &&
             !Contains(rocm_launch, "/dev/dri/renderD128") &&
             !Contains(rocm_launch, "/dev/dri:/dev/dri"),
         "ROCm must expose only the admitted render node and keep the assigned label");
  rocm["training_config"]["gpu_ids"] = json::array({"02"});
  reject_command(rocm, "ROCm rejects GPU indices with noncanonical spellings");
  rocm["training_config"]["gpu_ids"] = json::array({"GPU-fake"});
  reject_command(rocm, "ROCm rejects CUDA UUIDs");
  rocm["training_config"] = {{"dry_run", true}, {"gpu_ids", json::array({"0"})}};
  const auto rocm_dry_run = HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, rocm, output_root / "job.json", image);
  Expect(!Contains(rocm_dry_run, " --device ") &&
             Contains(rocm_dry_run, "CUDA_VISIBLE_DEVICES="),
         "A dry run must not receive GPU devices");
  const auto external_root = root / "models" / "external";
  fs::create_directories(external_root);
  const auto alternate_storage = output_root.parent_path();
  auto external = payload;
  external["_training_path_context"]["storage_root"] = alternate_storage.string();
  external["base_model_path"] = external_root.string();
  external["dataset_source"] = output_root.string();
  setenv("NAIM_NODE_TRAINING_MOUNT_ROOTS", "", 1);
  reject_command(external, "an opt-in Training policy accepted an external model mount");
  const auto external_link = alternate_storage / "external-link";
  fs::create_directory_symlink(external_root, external_link);
  external["base_model_path"] = external_link.string();
  reject_command(external, "a Training mount resolved outside the configured roots");
  setenv("NAIM_NODE_TRAINING_MOUNT_ROOTS", external_root.c_str(), 1);
  const auto allowed = HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, external, output_root / "job.json", image);
  Expect(Contains(allowed, external_link.string() + ":" + external_link.string() + ":ro"),
         "an approved external model directory was unavailable to Training");
  unsetenv("NAIM_NODE_TRAINING_MOUNT_ROOTS");
  external["base_model_path"] = external_root.string();
  const auto normal = HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, external, output_root / "job.json", image);
  Expect(Contains(normal, external_root.string()),
         "the optional Training mount policy changed an existing installation");

  auto unsafe = authenticated;
  unsafe["output_root"] = private_file.parent_path().string();
  reject_command(unsafe, "output must not archive private source profiles");
  unsafe["output_root"] = root.string();
  reject_command(unsafe, "output must not archive the storage root itself");
  unsafe["_training_path_context"]["storage_root"] =
      (root / "outputs").string();
  unsafe["output_root"] = dataset_dir.string();
  reject_command(unsafe, "output must stay inside the configured storage root");
  const auto outside_storage = root / "outputs" / "dataset-link";
  fs::create_directory_symlink(dataset_dir, outside_storage);
  unsafe["output_root"] = (outside_storage / "result").string();
  reject_command(unsafe, "an output link must not escape the storage root");
  unsafe = authenticated;
  const auto escape = root / "outputs" / "state-link";
  fs::create_directory_symlink(private_file.parent_path(), escape);
  unsafe["output_root"] = (escape / "result").string();
  reject_command(unsafe, "output links must not escape into private state");
  unsafe = authenticated;
  unsafe["base_model_path"] = private_file.string();
  reject_command(unsafe, "native model inputs must not mount private profiles");
  unsafe = authenticated;
  unsafe["dataset_source"] = (root / "missing.jsonl").string();
  reject_command(unsafe,
                 "a file input must not mount a private state ancestor");
  unsafe = authenticated;
  unsafe["runner_profile"] = "naim-executor";
  unsafe["training_config"]["executor_mounts"] = json::array({root.string()});
  reject_command(unsafe,
                 "executor inputs must not mount private state ancestors");
  unsafe["training_config"]["executor_mounts"] = json::array({escape.string()});
  reject_command(unsafe, "executor input links must not expose private state");
  auto nested_inputs = payload;
  nested_inputs["runner_profile"] = "naim-executor";
  const auto feature_dir = root / "feature-cache";
  fs::create_directories(feature_dir);
  nested_inputs["training_config"]["executor_inputs"] = {
      {"model",
       {{"artifact_contract_version", 2},
        {"path", model_dir.string()},
        {"dependency_bindings",
         {{"features",
           {{"artifact_contract_version", 2},
            {"path", feature_dir.string()}}}}}}}};
  const auto nested_command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, nested_inputs, output_root / "job.json", image);
  Expect(Contains(nested_command,
                  feature_dir.string() + ":" + feature_dir.string() + ":ro"),
         "a checked dependency outside the payload directory was not mounted "
         "read-only");
  nested_inputs["training_config"]["executor_inputs"]["model"]
               ["dependency_bindings"]["features"]["path"] =
                   private_file.string();
  reject_command(nested_inputs, "a nested dependency exposed private state");
  nested_inputs["training_config"]["executor_inputs"] = {
      {"report",
       {{"kind", "report"},
        {"dependency_bindings",
         {{"untrusted", {{"path", private_file.string()}}}}}}}};
  const auto report_command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, nested_inputs, output_root / "job.json", image);
  Expect(
      !Contains(report_command, private_file.string()),
      "a plain JSON report acquired a file mount through a dependency field");
  const auto separate = root / "node-state";
  const naim::hostd::TrainingPaths nested(
      {{"storage_root", (separate / "storage").string()},
       {"state_root", separate.string()},
       {"private_key_path", (separate / "node.key").string()}});
  nested.ValidateOutput(separate / "storage" / "run");
  nested.ValidateMount(separate / "storage");
  bool state_rejected = false;
  try {
    nested.ValidateMount(separate / "control");
  } catch (const std::runtime_error &) {
    state_rejected = true;
  }
  Expect(state_rejected,
         "a dedicated storage subtree must not permit other private state");
  const auto colocated = root / "colocated-storage-state";
  const naim::hostd::TrainingPaths private_receipts(
      {{"storage_root", colocated.string()}, {"state_root", colocated.string()}});
  for (const auto &path : {colocated / "training-gpu-receipts",
                           colocated / "training-gpu-receipts" / "receipt.json"}) {
    bool rejected = false;
    try { private_receipts.ValidateMount(path); }
    catch (const std::runtime_error &) { rejected = true; }
    Expect(rejected, "a Training mount exposed the private GPU receipt journal");
  }

  Expect(
      Contains(command, "python3 /runtime/training/runner.py --job-file"),
      "training command should invoke the training runner");

  const std::string harvest_image = "registry.example/naim/training-runtime@sha256:" +
      std::string(64, 'a');
  json harvest_job = payload;
  harvest_job["runner_profile"] = "naim-executor";
  harvest_job["training_config"]["gpu_ids"] = json::array({"GPU-a", "GPU-b"});
  harvest_job["training_config"]["gpu_lease_id"] = "already-settled";
  harvest_job["training_config"]["executor_manifest"]["image"] = harvest_image;
  harvest_job["training_credentials_file"] = "/missing-private-credentials";
  harvest_job["gpu_lease_deadline_monotonic_ms"] = 1;
  const auto harvest_command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, harvest_job, output_root / "job.json", harvest_image, true);
  Expect(Contains(harvest_command, "--runtime=runc --network none") &&
             Contains(harvest_command, "NVIDIA_VISIBLE_DEVICES=void") &&
             Contains(harvest_command, "checkpoint_harvest.py --job-file") &&
             !Contains(harvest_command, "timeout ") &&
             !Contains(harvest_command, "--gpus") &&
             !Contains(harvest_command, "--detach") &&
             !Contains(harvest_command, "lease_watchdog.py") &&
             !Contains(harvest_command, "runner.py") &&
             !Contains(harvest_command, "naim.training.node=") &&
             !Contains(harvest_command, "/missing-private-credentials"),
         "checkpoint verification could start compute, use credentials or join the GPU supervisor");

  json distributed = payload;
  distributed["training_config"] =
      json{{"gpu_ids", json::array({"GPU-a", "GPU-b"})}};
  const auto distributed_command =
      naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, distributed, output_root / "job.json", image);
  Expect(Contains(distributed_command, "device=GPU-a,GPU-b"),
         "only selected GPUs must be visible");
  Expect(!Contains(distributed_command, "--gpus all"),
         "all-GPU access must not be used");
  Expect(Contains(distributed_command, "--nproc_per_node=2"),
         "two selected GPUs need two ranks");
  json preparation = payload;
  preparation["method"] = "dataset_prepare";
  preparation["base_model_path"] = output_root.string();
  preparation["dataset_source"] = output_root.string();
  preparation["training_config"] = json{{"gpu_ids", json::array()}};
  const auto preparation_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, preparation, output_root / "job.json", image);
  Expect(!Contains(preparation_command, "--gpus"), "dataset preparation must not allocate a GPU");
  Expect(Contains(preparation_command, "--runtime=runc") &&
             Contains(preparation_command, "NVIDIA_VISIBLE_DEVICES=void") &&
             Contains(preparation_command, "CUDA_VISIBLE_DEVICES="),
         "file-only preparation inherited GPU access from its image or Docker defaults");
  Expect(!Contains(preparation_command, output_root.string() + ":" + output_root.string() + ":ro"),
         "preparation output must not have duplicate read-only mounts");
  auto hub = preparation;
  hub["training_config"]["dataset_recipe"]["type"] = "hub_speech";
  const auto cache = output_root.parent_path() / "source-download-cache";
  const auto hub_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, hub, output_root / "job.json", image);
  Expect(fs::is_directory(cache) && Contains(hub_command, cache.string() + ":" + cache.string() + ":rw"),
         "Hub source cache must be persistent and visible inside the preparation container");
  fs::remove(cache);
  fs::create_directory_symlink(dataset_dir, cache);
  const auto linked_cache_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, hub, output_root / "job.json", image);
  Expect(Contains(linked_cache_command, cache.string() + ":" + cache.string() + ":rw"),
         "reused source cache must retain the path visible to the runtime");
  json shared_vocabulary = payload;
  shared_vocabulary["training_config"]["vocabulary_root"] = model_dir.string();
  const auto shared_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, shared_vocabulary, output_root / "job.json", image);
  const auto mount = model_dir.string() + ":" + model_dir.string() + ":ro";
  Expect(shared_command.find(mount) == shared_command.rfind(mount),
         "a model and vocabulary in one directory must share one Docker mount");
  json mixture = preparation;
  mixture["training_config"]["dataset_recipe"]["sources"] = json::array({
      json{{"name", "source"}, {"dataset_root", dataset_dir.string()}}});
  const auto mixture_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, mixture, output_root / "job.json", image);
  Expect(Contains(mixture_command, dataset_dir.string() + ":" + dataset_dir.string() + ":ro"),
         "mixture preparation must read source versions without copying them");
  distributed["training_config"]["feature_cache_paths"] = json::array({dataset_dir.string(), model_dir.string()});
  const auto caches_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, distributed, output_root / "job.json", image);
  Expect(Contains(caches_command, dataset_dir.string() + ":" + dataset_dir.string() + ":ro"),
         "multiple feature caches must be mounted read-only");
  auto restoration = preparation;
  restoration["base_model_path"] = model_dir.string();
  restoration["dataset_source"] = model_dir.string();
  restoration["training_config"]["checkpoint_export"] = true;
  restoration["training_config"]["checkpoint_path"] = (dataset_dir / "model.safetensors").string();
  const auto restore_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, restoration, output_root / "job.json", image);
  Expect(Contains(restore_command, model_dir.string() + ":" + model_dir.string() + ":ro") &&
         Contains(restore_command, dataset_dir.string() + ":" + dataset_dir.string() + ":ro"),
         "checkpoint restoration must mount both immutable weight sources read-only");
  Expect(!Contains(restore_command, "--gpus"), "checkpoint restoration must allocate no GPU");
  auto finalization = payload;
  finalization["runner_profile"] = "naim-executor";
  finalization["assignment_id"] = 77;
  finalization["training_credentials_file"] = private_file.string();
  finalization["training_config"]["gpu_ids"] = json::array({"GPU-test"});
  finalization["training_config"]["gpu_lease_id"] = "expired-lease";
  const std::string pinned =
      "example.invalid/runtime@sha256:" + std::string(64, 'c');
  finalization["training_config"]["executor_manifest"] = {{"image", pinned}};
  const auto cpu_command =
      HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
          command_support, finalization, output_root / "job.json", pinned,
          false, true);
  Expect(Contains(cpu_command, "executor_finalization.py") &&
             Contains(cpu_command, "--network none") &&
             Contains(cpu_command, "--runtime=runc") &&
             !Contains(cpu_command, "--gpus") &&
             !Contains(cpu_command, "lease_watchdog.py") &&
             !Contains(cpu_command, "training-credentials") &&
             Contains(cpu_command, "naim.training.assignment=77") &&
             !Contains(cpu_command, "naim.training.node="),
         "result finalization acquired GPU access, source credentials or a GPU "
         "monitor identity");
  bool wrong_finalizer = false;
  try {
    HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
        command_support, finalization, output_root / "job.json",
        "example.invalid/runtime@sha256:" + std::string(64, 'd'), false, true);
  } catch (const std::runtime_error &) {
    wrong_finalizer = true;
  }
  Expect(wrong_finalizer,
         "an unselected result verification image was accepted");

  auto verification = preparation;
  verification["training_config"]["input_preparation"] = true;
  verification["training_config"]["feature_cache_paths"] = json::array({model_dir.string()});
  const auto verification_command = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, verification, output_root / "job.json", image);
  Expect(Contains(verification_command, model_dir.string() + ":" + model_dir.string() + ":ro"),
         "CPU verification must keep feature caches read-only");
  Expect(!Contains(verification_command, "--gpus"), "feature verification must not allocate a GPU");
  const auto prepared_source = dataset_dir / "prepared";
  std::filesystem::create_directories(prepared_source);
  std::ofstream(prepared_source / "dataset-version.json") << "{}";
  verification["training_config"]["dataset_sources"] = json::array({json{{"dataset_root", prepared_source.string()}, {"cache_root", dataset_dir.string()}}});
  const auto source_verification = naim::hostd::HostdTrainingRuntimeCommandSupport::BuildDockerRunCommand(
      command_support, verification, output_root / "job.json", image);
  Expect(Contains(source_verification, dataset_dir.string() + ":" + dataset_dir.string() + ":rw"),
         "prepared mixture sources need their cache archive and verification lock mounted");

  naim::hostd::HostdTrainingProgressSampler sampler;
  int forwarded = 0;
  for (int index = 0; index < 100000; ++index)
    forwarded += sampler.ShouldForward("events", json{{"phase", "verifying-inputs"}, {"file", "audio.flac"}, {"ts", 1000 + index / 1000}});
  Expect(forwarded == 50, "file-check backlog was not bounded by time");
  naim::hostd::HostdTrainingProgressSampler sdk_sampler;
  int sdk_forwarded = 0;
  for (int index = 0; index < 100000; ++index)
    sdk_forwarded += sdk_sampler.ShouldForward("events", json{
        {"phase", "verifying-inputs"}, {"file", "audio.flac"},
        {"ts", 1792330000.0 + static_cast<double>(index) / 1000}});
  Expect(sdk_forwarded == 50,
         "fractional SDK timestamps bypassed file-check sampling");
  Expect(sdk_sampler.ShouldForward("events", json{
      {"phase", "verifying-inputs"}, {"file", "audio.flac"},
      {"ts", 1792330099.75}, {"error_message", "checksum failure"}}),
      "fractional timestamps removed a file-check diagnostic");

  Expect(sampler.ShouldForward("events", json{{"phase", "verifying-inputs"}, {"file", "audio.flac"}, {"ts", 1099}, {"message", "checksum failure"}}),
         "file-check diagnostics must not be sampled");
  Expect(sampler.ShouldForward("metrics", json{{"phase", "verifying-inputs"}, {"file", "audio.flac"}, {"ts", 1099}}),
         "file verification measurements must be retained");
  Expect(sampler.ShouldForward("logs", json{{"level", "error"}, {"message", "failed"}}), "error logs must be retained");
  Expect(sampler.ShouldForward("events", json{{"phase", "completed"}}), "terminal events must be retained");
  try {
    naim::hostd::HostdTrainingRuntimeCommandSupport::ValidatePayload(
        json{{"job_id", "missing-model"}});
    throw std::runtime_error("missing base_model_path should throw");
  } catch (const std::runtime_error& error) {
    Expect(
        std::string(error.what()).find("base_model_path") != std::string::npos,
        "missing base_model_path should be reported");
  }

  std::error_code error;
  if (const char* binary = std::getenv("NAIM_NODE_ASSIGNMENT_FIXTURE")) {
    const auto db_path = (root / "publication-recovery.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    json recovery = payload;
    recovery["job_id"] = "retained-compute";
    naim::ModelTrainingJobRecord publication_job;
    publication_job.id = "retained-compute";
    publication_job.node_name = "compute";
    publication_job.status = "running";
    publication_job.training_config_json = "{}";
    store.UpsertModelTrainingJob(publication_job);
    recovery["base_model_path"] = (root / "missing-model").string();
    recovery["dataset_source"] = (root / "missing-dataset.jsonl").string();
    const std::string invoke = command_support.ShellQuote(binary) + " " +
        command_support.ShellQuote(db_path) + " compute " +
        command_support.ShellQuote(root.string()) + " " +
        command_support.ShellQuote((root / "state").string());
    const auto enqueue = [&](const std::string& plane) {
      naim::HostAssignment assignment;
      assignment.node_name = "compute";
      assignment.plane_name = plane;
      assignment.assignment_type = "model-training-run";
      assignment.desired_state_json = recovery.dump();
      assignment.max_attempts = 3;
      store.EnqueueHostAssignments({assignment});
      const auto claimed = store.ClaimNextHostAssignment("compute");
      Expect(claimed.has_value(), "recovery assignment should be claimed");
      store.TransitionClaimedHostAssignment(claimed->id, naim::HostAssignmentStatus::Pending);
      return claimed->id;
    };
    const int id = enqueue("training:retained-compute");
    fs::create_directories(output_root / "reports");
    const auto saved_path = output_root / "reports" / ("assignment-" + std::to_string(id) + ".json");
    const json completed{{"job_id", "retained-compute"}, {"assignment_id", id},
                         {"status", "completed"}, {"gpu_budget_used_hours", 1.03}};
    { std::ofstream saved(saved_path); saved << completed.dump(); }
    Expect(command_support.RunCommandOk(invoke), "the recovery command should finish");
    Expect(store.LoadHostAssignment(id)->status == naim::HostAssignmentStatus::Applied,
           "a finished compute report should complete recovery without model inputs or a compute container");
    std::ifstream preserved(saved_path);
    json original;
    preserved >> original;
    Expect(original == completed, "recovery must preserve the original compute and budget record");

    recovery["training_config"]["storage_publication"] = {
        {"node_name", "compute"}, {"relative_root", "training"}};
    const int local_publication = enqueue("training:local-publication");
    const auto local_archive =
        output_root /
        ("publication-" + std::to_string(local_publication) + ".tar");
    auto local_report = completed;
    local_report["assignment_id"] = local_publication;
    {
      std::ofstream saved(
          output_root / "reports" /
          ("assignment-" + std::to_string(local_publication) + ".json"));
      saved << local_report.dump();
    }
    Expect(command_support.RunCommandOk(invoke),
           "local publication should not need a LAN upload ticket");
    std::ifstream local_output(output_root / "training-report.json");
    json published;
    local_output >> published;
    Expect(store.LoadHostAssignment(local_publication)->status ==
                   naim::HostAssignmentStatus::Applied &&
               published.at("storage_publication").at("status") == "verified" &&
               fs::is_regular_file(local_archive) &&
               published.at("storage_publication").at("relative_path") ==
                   local_archive.lexically_relative(root).generic_string() &&
               published.at("storage_publication").at("archive_sha256") ==
                   naim::ComputeFileSha256Hex(local_archive.string()),
           "local publication must retain its verified archive on canonical "
           "storage");
    Expect(published.at("gpu_budget_used_hours") ==
               completed.at("gpu_budget_used_hours"),
           "local publication must preserve the original compute cost");

    recovery["training_config"]["storage_publication"] = {
        {"format", "files-v2"}, {"node_name", "compute"}, {"relative_root", "training"}};
    const int files_publication = enqueue("training:files-publication");
    auto files_report = completed;
    files_report["assignment_id"] = files_publication;
    files_report["outputs"] = json::object();
    { std::ofstream saved(output_root / "reports" /
        ("assignment-" + std::to_string(files_publication) + ".json"));
      saved << files_report.dump(); }
    Expect(command_support.RunCommandOk(invoke), "file publication recovery did not finish");
    std::ifstream files_output(output_root / "training-report.json");
    json files_saved;
    files_output >> files_saved;
    const auto receipt = files_saved.at("storage_publication");
    const auto canonical_report = root / receipt.at("report_relative_path").get<std::string>();
    Expect(store.LoadHostAssignment(files_publication)->status ==
                   naim::HostAssignmentStatus::Applied &&
               receipt.at("type") == "files-v2" &&
               receipt.at("status") == "verified" &&
               fs::is_regular_file(canonical_report) &&
               naim::ComputeFileSha256Hex(canonical_report.string()) ==
                   receipt.at("report_sha256").get<std::string>() &&
               !fs::exists(output_root /
                           ("publication-" + std::to_string(files_publication) +
                            ".tar")) &&
               files_saved.at("gpu_budget_used_hours") ==
                   completed.at("gpu_budget_used_hours"),
           "report-only publication created an archive, lost its storage "
           "report or changed GPU use");

    // A recovered result must not overwrite the prior immutable report of
    // this same assignment. Both publication versions remain verifiable.
    auto revised_report = files_report;
    revised_report["finalization_note"] = "checked recovered export";
    {
      std::ofstream saved(
          output_root / "reports" /
          ("assignment-" + std::to_string(files_publication) + ".json"));
      saved << revised_report.dump();
    }
    store.UpdateHostAssignmentStatus(files_publication,
                                     naim::HostAssignmentStatus::Failed);
    Expect(store.RetryFailedHostAssignment(files_publication,
                                           "retry checked export publication"),
           "the original publication could not retry");
    Expect(command_support.RunCommandOk(invoke),
           "revised result publication failed");
    json revised;
    {
      std::ifstream input(output_root / "training-report.json");
      input >> revised;
    }
    const auto revised_publication = revised.at("storage_publication");
    const auto revised_path =
        root /
        revised_publication.at("report_relative_path").get<std::string>();
    Expect(
        store.LoadHostAssignment(files_publication)->status ==
                naim::HostAssignmentStatus::Applied &&
            revised_path != canonical_report &&
            fs::is_regular_file(revised_path) &&
            naim::ComputeFileSha256Hex(canonical_report.string()) ==
                receipt.at("report_sha256").get<std::string>() &&
            naim::ComputeFileSha256Hex(revised_path.string()) ==
                revised_publication.at("report_sha256").get<std::string>(),
        "same-assignment recovery overwrote an immutable publication report");

    recovery["training_config"]["storage_publication"] = {
        {"node_name", "storage"}, {"relative_root", "training"}};
    const int publication = enqueue("training:publication-failure");
    const auto archive =
        output_root / ("publication-" + std::to_string(publication) + ".tar");
    json retained = completed;
    retained["assignment_id"] = publication;
    {
      std::ofstream saved(
          output_root / "reports" /
          ("assignment-" + std::to_string(publication) + ".json"));
      saved << retained.dump();
    }
    Expect(command_support.RunCommandOk(invoke),
           "the publication recovery command should finish");
    std::ifstream failed_output(output_root / "training-report.json");
    json failed_publication;
    failed_output >> failed_publication;
    const auto publication_assignment = *store.LoadHostAssignment(publication);
    const bool exhausted = publication_assignment.attempt_count >=
                           publication_assignment.max_attempts;
    Expect(failed_publication.at("status") == (exhausted ? "failed" : "publishing") &&
               publication_assignment.status == (exhausted ? naim::HostAssignmentStatus::Failed : naim::HostAssignmentStatus::Pending) &&
               fs::exists(archive) && !fs::exists(archive.string() + ".partial"),
           "publication failure must keep its output and archive within the recorded attempt limit");
    Expect(failed_publication.at("storage_publication").at("error").get<std::string>().find(
               "upload ticket unavailable") != std::string::npos,
           "publication failure must retain the transport cause");

    if (!exhausted)
      Expect(command_support.RunCommandOk(invoke), "the final publication attempt should finish");
    const auto final_publication = *store.LoadHostAssignment(publication);
    Expect(final_publication.status == naim::HostAssignmentStatus::Failed &&
               final_publication.attempt_count == final_publication.max_attempts,
           "publication retries must stop at the configured attempt limit");
    std::ifstream unchanged_report(output_root / "reports" /
        ("assignment-" + std::to_string(publication) + ".json"));
    json unchanged; unchanged_report >> unchanged;
    Expect(unchanged == retained, "publication retry must not change compute or GPU cost");

    const int failed_compute = enqueue("training:failed-compute");
    { std::ofstream saved(output_root / "reports" /
          ("assignment-" + std::to_string(failed_compute) + ".json")); saved << json{
        {"job_id", "retained-compute"}, {"assignment_id", failed_compute}, {"status", "failed"}}.dump(); }
    Expect(!command_support.RunCommandOk(invoke), "the rejected recovery command must return a failure");
    Expect(store.LoadHostAssignment(failed_compute)->status != naim::HostAssignmentStatus::Applied &&
               store.LoadHostAssignment(failed_compute)->status_message.find("new assignment") != std::string::npos,
           "retry must not run GPU computation twice under one budget entry");

    recovery = payload;
    recovery["output_root"] = (root / "state").string();
    // A controller payload cannot replace the boundary from the worker config.
    recovery["_training_path_context"]["state_root"] =
        (root / "unrelated-state").string();
    const int unsafe_assignment = enqueue("training:private-output");
    Expect(!command_support.RunCommandOk(invoke),
           "a private output assignment must fail before execution");
    Expect(store.LoadHostAssignment(unsafe_assignment)->status !=
                   naim::HostAssignmentStatus::Applied &&
               !fs::exists(root / "state" /
                           ("training-job-" +
                            std::to_string(unsafe_assignment) + ".json")),
           "the worker must replace forged path context before writing a job");
  }
  if (const char *binary = std::getenv("NAIM_NODE_ASSIGNMENT_FIXTURE")) {
    // Block training reconciliation until a queued control reaches Docker.
    // The old synchronous order times out before it can process that control.
    const auto directory = root / "concurrent-reconciliation";
    const auto tools = directory / "bin";
    fs::create_directories(tools);
    const auto started = directory / "reconciliation-started";
    const auto released = directory / "control-delivered";
    const auto timed_out = directory / "reconciliation-timeout";
    const auto docker = tools / "docker";
    {
      std::ofstream script(docker);
      script
          << "#!/bin/sh\ncase \"$1\" in\n"
          << "ps) : > " << command_support.ShellQuote(started.string())
          << "\ncount=0\nwhile [ ! -f "
          << command_support.ShellQuote(released.string())
          << " ]; do\ncount=$((count+1))\nif [ \"$count\" -ge 100 ]; then\n: > "
          << command_support.ShellQuote(timed_out.string())
          << "\nexit 1\nfi\nsleep 0.05\ndone\n;;\n"
          << "inspect) count=0\nwhile [ ! -f "
          << command_support.ShellQuote(started.string())
          << " ]; do\ncount=$((count+1))\n[ \"$count\" -ge 100 ] && exit "
             "1\nsleep 0.05\ndone\n: > "
          << command_support.ShellQuote(released.string())
          << "\nprintf '%s\\n' "
             "'{\"Running\":false,\"Status\":\"exited\",\"ExitCode\":0}'\n;;"
             "\nesac\n";
    }
    fs::permissions(docker, fs::perms::owner_all);
    const auto database = (directory / "controller.sqlite").string();
    naim::ControllerStore concurrent(database);
    concurrent.Initialize();
    naim::HostAssignment control;
    control.node_name = "compute";
    control.plane_name = "training-control:concurrent";
    control.assignment_type = "model-training-control";
    control.desired_state_json =
        json{{"action", "reconcile"},
             {"job_id", "concurrent"},
             {"assignment_id", 1},
             {"node_name", "compute"},
             {"output_root", (directory / "output").string()}}
            .dump();
    concurrent.EnqueueHostAssignments({control});
    const auto executable_path =
        tools.string() + ":" + (std::getenv("PATH") ? std::getenv("PATH") : "");
    const auto invoke =
        "env PATH=" + command_support.ShellQuote(executable_path) + " " +
        command_support.ShellQuote(binary) + " " +
        command_support.ShellQuote(database) + " compute " +
        command_support.ShellQuote(directory.string()) + " " +
        command_support.ShellQuote((directory / "state").string());
    Expect(command_support.RunCommandOk(invoke),
           "concurrent reconciliation command failed");
    const auto assignments = concurrent.LoadHostAssignments("compute");
    Expect(fs::exists(started) && fs::exists(released) &&
               !fs::exists(timed_out) && assignments.size() == 1 &&
               assignments[0].status == naim::HostAssignmentStatus::Applied,
           "training reconciliation blocked a queued interactive control");
  }
  if (const char *binary = std::getenv("NAIM_NODE_ASSIGNMENT_FIXTURE")) {
    // Two retained transfers wait for a control. A third work item must stay
    // pending until a launcher is free. No model or GPU is used by this test.
    const auto directory = root / "retained-launcher-controls";
    const auto tools = directory / "bin";
    fs::create_directories(tools);
    naim::ControllerStore store((directory / "controller.sqlite").string());
    store.Initialize();
    std::vector<std::string> containers;
    for (int index = 0; index < 3; ++index) {
      const auto id = "retained-" + std::to_string(index);
      const auto output = directory / id;
      fs::create_directories(output / "reports");
      auto retained = payload;
      retained["job_id"] = id;
      retained["output_root"] = output.string();
      retained["base_model_path"] = (directory / "absent-model").string();
      retained["dataset_source"] = (directory / "absent-data").string();
      naim::ModelTrainingJobRecord job;
      job.id = id;
      job.node_name = "compute";
      job.status = "running";
      job.output_root = output.string();
      job.training_config_json = retained.at("training_config").dump();
      store.UpsertModelTrainingJob(job);
      naim::HostAssignment assignment;
      assignment.node_name = "compute";
      assignment.plane_name = "training:" + id;
      assignment.assignment_type = "model-training-run";
      assignment.desired_state_json = retained.dump();
      store.EnqueueHostAssignments({assignment});
      const auto saved = store.LoadHostAssignments("compute", std::nullopt,
                                                    assignment.plane_name).back();
      retained["assignment_id"] = saved.id;
      retained["node_name"] = "compute";
      containers.push_back(
          naim::hostd::HostdTrainingRuntimeCommandSupport::ContainerName(retained));
      std::ofstream report(output / "reports" /
                           ("assignment-" + std::to_string(saved.id) + ".json"));
      report << json{{"job_id", id}, {"assignment_id", saved.id},
                     {"status", "completed"}}.dump();
    }
    naim::HostAssignment control;
    control.node_name = "compute";
    control.plane_name = "training-control:launchers";
    control.assignment_type = "model-training-control";
    control.desired_state_json = json{{"action", "reconcile"},
        {"job_id", "launchers"}, {"assignment_id", 1000},
        {"node_name", "compute"},
        {"output_root", (directory / "control").string()}}.dump();
    store.EnqueueHostAssignments({control});
    const auto released = directory / "control-delivered";
    const auto timeout = directory / "timeout";
    const auto overflow = directory / "launcher-overflow";
    {
      std::ofstream script(tools / "docker");
      script << "#!/bin/sh\ncase \"$1\" in\nps|info) exit 0;;\ninspect)\ncase \"$*\" in\n";
      for (std::size_t index = 0; index < containers.size(); ++index) {
        const auto started = directory / ("started-" + std::to_string(index));
        script << "*" << containers[index] << "*)\n: > "
               << command_support.ShellQuote(started.string()) << "\n";
        if (index == 2)
          script << "[ -f " << command_support.ShellQuote(released.string())
                 << " ] || : > " << command_support.ShellQuote(overflow.string()) << "\n";
        script << "count=0\nwhile [ ! -f " << command_support.ShellQuote(released.string())
               << " ]; do\ncount=$((count+1))\nif [ \"$count\" -ge 100 ]; then\n: > "
               << command_support.ShellQuote(timeout.string())
               << "\nexit 1\nfi\nsleep 0.05\ndone\nexit 1;;\n";
      }
      script << "*) count=0\nwhile [ ! -f "
             << command_support.ShellQuote((directory / "started-0").string())
             << " ] || [ ! -f "
             << command_support.ShellQuote((directory / "started-1").string())
             << " ]; do\ncount=$((count+1))\n[ \"$count\" -ge 100 ] && exit 1\nsleep 0.05\ndone\n: > "
             << command_support.ShellQuote(released.string())
             << "\nprintf '%s\\n' '{\"Running\":false,\"ExitCode\":0}'\n;;\nesac\n;;\nesac\n";
    }
    fs::permissions(tools / "docker", fs::perms::owner_all);
    const auto executable_path = tools.string() + ":" +
                                (std::getenv("PATH") ? std::getenv("PATH") : "");
    const auto invoke = "env PATH=" + command_support.ShellQuote(executable_path) +
        " " + command_support.ShellQuote(binary) + " " +
        command_support.ShellQuote(store.db_path()) + " compute " +
        command_support.ShellQuote(directory.string()) + " " +
        command_support.ShellQuote((directory / "state").string());
    Expect(command_support.RunCommandOk(invoke), "bounded launcher control check failed");
    auto assignments = store.LoadHostAssignments("compute");
    if (std::any_of(assignments.begin(), assignments.end(), [](const auto &assignment) {
          return assignment.status == naim::HostAssignmentStatus::Pending;
        })) {
      Expect(command_support.RunCommandOk(invoke), "deferred retained work did not finish");
      assignments = store.LoadHostAssignments("compute");
    }
    Expect(fs::exists(released) && !fs::exists(timeout) && !fs::exists(overflow) &&
               assignments.size() == 4 &&
               std::all_of(assignments.begin(), assignments.end(), [](const auto &assignment) {
                 return assignment.status == naim::HostAssignmentStatus::Applied;
               }),
           "retained transfers blocked control, exceeded launcher capacity or lost work");
  }
  if (const char *binary = std::getenv("NAIM_NODE_ASSIGNMENT_FIXTURE")) {
    // Only a confirmed outcome removes a stopped container. The workspace
    // files stay, and a lost lease without a receipt keeps its container.
    const auto directory = root / "closed-containers";
    const auto tools = directory / "bin";
    const auto removed = directory / "removed";
    fs::create_directories(tools);
    naim::ControllerStore store((directory / "controller.sqlite").string());
    store.Initialize();
    std::string names, inspections;
    fs::path unchanged_cursor;
    fs::file_time_type cursor_time;
    for (const std::string name : {"closed", "lost-lease"}) {
      const auto output = directory / name;
      fs::create_directories(output);
      naim::ModelTrainingJobRecord job;
      job.id = name;
      job.node_name = "compute";
      job.status = "failed";
      job.output_root = output.string();
      job.training_config_json = "{}";
      store.UpsertModelTrainingJob(job);
      naim::HostAssignment assignment;
      assignment.node_name = "compute";
      assignment.plane_name = "training:" + name;
      assignment.assignment_type = "model-training-run";
      assignment.desired_state_json = json{{"job_id", name}}.dump();
      const int id = store.EnsureHostAssignment(assignment);
      const json report = {
          {"job_id", name}, {"assignment_id", id}, {"status", "failed"}};
      store.UpdateHostAssignmentStatus(id, naim::HostAssignmentStatus::Claimed);
      if (name == "closed")
        store.UpdateHostAssignmentProgress(id, json{{"report", report}}.dump());
      store.UpdateHostAssignmentStatus(id, naim::HostAssignmentStatus::Failed);
      {
        std::ofstream file(output /
                           ("training-job-" + std::to_string(id) + ".json"));
        file << json{{"job_id", name},
                     {"output_root", output.string()},
                     {"training_config", json::object()}}
                    .dump();
      }
      { std::ofstream(output / "training-report.json") << report.dump(); }
      if (name == "lost-lease") {
        const auto cursor =
            output / ("supervisor-" + std::to_string(id) + ".json");
        { std::ofstream(cursor) << json{{"logs", 0}}.dump(); }
        fs::last_write_time(cursor, fs::file_time_type::clock::now() -
                                        std::chrono::hours(1));
        unchanged_cursor = cursor;
        cursor_time = fs::last_write_time(cursor);
      }
      // A failed assignment does not accept more logs.
      if (name == "closed")
        std::ofstream(output / "logs.jsonl")
            << json{{"attempt", id}, {"level", "info"}, {"message", "late"}}
                   .dump()
            << "\n";
      names += " " + name;
      inspections += "*" + name + ") printf '%s\\n' " +
                     command_support.ShellQuote(json{
                         {"labels",
                          {{"naim.training.assignment", std::to_string(id)},
                           {"naim.training.job", name},
                           {"naim.training.output", output.string()}}},
                         {"state", {{"Running", false}, {"ExitCode", 1}}}}
                                                    .dump()) +
                     ";;\n";
    }
    {
      std::ofstream script(tools / "docker");
      script << "#!/bin/sh\ncase \"$1\" in\nps) case \"$*\" in\n"
             << "*.Names*) printf '%s\\n'" << names << ";;\nesac;;\n"
             << "inspect) case \"$*\" in\n"
             << inspections << "esac;;\n"
             << "rm) shift; printf '%s\\n' \"$*\" >> "
             << command_support.ShellQuote(removed.string()) << ";;\nesac\n";
    }
    fs::permissions(tools / "docker", fs::perms::owner_all);
    // The worker must use its own paths, not paths from the assignment.
    const auto workspace = directory / "training/workflows/run/job";
    fs::create_directories(workspace / "native");
    { std::ofstream(workspace / "native/weights.bin") << "weights"; }
    { std::ofstream(workspace / "control.json") << "saved"; }
    int inspections_found = 0;
    for (const std::string output :
         {workspace.string(), (directory / "state").string()}) {
      naim::HostAssignment inspection;
      inspection.node_name = "compute";
      inspection.plane_name =
          "training-inspection:" + std::to_string(inspections_found++);
      inspection.assignment_type = "model-training-control";
      inspection.max_attempts = 1;
      inspection.desired_state_json = json{
          {"action", "inspect_workspace"},
          {"job_id", "job"},
          {"run_id", "run"},
          {"assignment_id", 1},
          {"output_root", output},
          {"copies", json::array()},
          {"_training_path_context",
           {{"storage_root", "/forged"},
            {"state_root", "/forged"}}}}.dump();
      store.EnsureHostAssignment(inspection);
    }
    const auto executable_path =
        tools.string() + ":" + (std::getenv("PATH") ? std::getenv("PATH") : "");
    const auto invoke =
        "env PATH=" + command_support.ShellQuote(executable_path) + " " +
        command_support.ShellQuote(binary) + " " +
        command_support.ShellQuote(store.db_path()) + " compute " +
        command_support.ShellQuote(directory.string()) + " " +
        command_support.ShellQuote((directory / "state").string());
    // The invalid second inspection can make this command return an error.
    (void)command_support.RunCommandOk(invoke);
    std::string calls;
    {
      std::ifstream input(removed);
      calls.assign(std::istreambuf_iterator<char>(input), {});
    }
    Expect(calls == "closed\n",
           "reconciliation kept a closed container, removed an unconfirmed "
           "container or used a forced removal: " +
               calls);
    // One worker pass can end before it claims both inspections.
    const auto pending = [&] {
      for (const std::string plane :
           {"training-inspection:0", "training-inspection:1"}) {
        const auto status =
            store.LoadHostAssignments("compute", std::nullopt, plane)
                .at(0)
                .status;
        if (status == naim::HostAssignmentStatus::Pending ||
            status == naim::HostAssignmentStatus::Claimed)
          return true;
      }
      return false;
    };
    for (int pass = 0; pass < 5 && pending(); ++pass)
      (void)command_support.RunCommandOk(invoke);
    const auto inspected = store
                               .LoadHostAssignments("compute", std::nullopt,
                                                    "training-inspection:0")
                               .at(0);
    Expect(inspected.status == naim::HostAssignmentStatus::Applied,
           "the worker did not inspect its own workspace: " +
               inspected.status_message);
    const auto inventory =
        json::parse(inspected.progress_json).at("probe").at("inventory");
    Expect(inventory.at("started") == true &&
               inventory.at("unpublished")[0].at("path") ==
                   "native/weights.bin",
           "the worker inspection missed an unpublished file");
    Expect(store.LoadHostAssignments("compute", std::nullopt,
                                     "training-inspection:1")
                   .at(0)
                   .status == naim::HostAssignmentStatus::Failed,
           "the worker inspected a directory outside the workspace");
    {
      std::ifstream control(workspace / "control.json");
      const std::string saved((std::istreambuf_iterator<char>(control)), {});
      Expect(saved == "saved" && !fs::exists(directory / "state/control.json"),
             "an inspection changed a control file");
    }
    Expect(fs::exists(directory / "closed/logs.jsonl") &&
               fs::exists(directory / "closed/training-report.json") &&
               fs::exists(directory / "lost-lease/training-report.json"),
           "container removal changed the workspace files");
    Expect(fs::last_write_time(unchanged_cursor) == cursor_time,
           "reconciliation wrote an unchanged log position again");
  }
  fs::remove_all(root, error);
  std::cout << "ok: hostd-training-runtime-command-support\n";
  return 0;
}
