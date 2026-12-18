#include "naim/host/app/hostd_training_workspace_release.h"
#include "naim/security/crypto_utils.h"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
void Require(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class F> void Refuse(F operation, const char *message) {
  bool refused = false;
  try {
    operation();
  } catch (const std::exception &) {
    refused = true;
  }
  Require(refused, message);
}
void Write(const fs::path &path, const std::string &bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream file(path, std::ios::binary);
  file << bytes;
  if (!file)
    throw std::runtime_error("Could not write cleanup fixture.");
}
struct Fixture {
  fs::path base, storage, state, root, manifest;
  Json payload;
  naim::hostd::TrainingFileReleaseIO io;
  explicit Fixture(const std::string &label) {
    base = fs::temp_directory_path() /
           ("naim-cleanup-" + label + "-" +
            std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(base);
    base = fs::canonical(base);
    storage = base / "storage";
    state = base / "state";
    fs::create_directories(storage);
    fs::create_directories(state);
    const auto sha = naim::ComputeSha256Hex("fixture-model");
    root = storage / "training/artifacts/v2" / sha;
    const std::string bytes = "synthetic-weights";
    Write(root / "payload/weights.bin", bytes);
    const Json document{
        {"artifact_contract_version", 2},
        {"kind", "model"},
        {"format", "fixture"},
        {"sha256", sha},
        {"dependencies", Json::array()},
        {"files", Json::array({{{"path", "weights.bin"},
                                {"size_bytes", bytes.size()},
                                {"sha256", naim::ComputeSha256Hex(bytes)}}})}};
    const auto manifest_sha = naim::ComputeSha256Hex(document.dump());
    manifest =
        storage / "training/artifacts/manifests" / (manifest_sha + ".json");
    Write(manifest, document.dump());
    Json plan{{"cleanup_id", naim::ComputeSha256Hex(label)},
              {"node_name", "store01"},
              {"targets", Json::array({{{"sha256", sha},
                                        {"node_name", "store01"},
                                        {"manifest_path", manifest.string()},
                                        {"manifest_sha256", manifest_sha},
                                        {"size_bytes", bytes.size()},
                                        {"root_relative_path",
                                         "training/artifacts/v2/" + sha}}})}};
    plan["cleanup_key"] = naim::ComputeSha256Hex(plan.dump());
    payload = {
        {"plan", plan},
        {"_training_path_context",
         {{"storage_root", storage.string()}, {"state_root", state.string()}}}};
    io.inspect_containers = [] { return Json::array(); };
    io.verify_outputs = [] {};
    Write(storage / "datasets/original.txt", "Keep dataset");
  }
  ~Fixture() {
    std::error_code error;
    fs::remove_all(base, error);
  }
  Json Run() { return naim::hostd::CleanupTrainingArtifactFiles(payload, io); }
};
} // namespace
int hostd_training_artifact_cleanup_tests() {
  {
    Fixture test("complete");
    const auto result = test.Run();
    Require(result.at("complete") && !fs::exists(test.root),
            "checked model was not removed");
    Require(fs::exists(test.manifest) &&
                fs::exists(test.storage / "datasets/original.txt"),
            "cleanup removed manifest or dataset");
    Require(test.Run() == result,
            "repeated cleanup did not retain its receipt");
  }
  {
    Fixture test("unlisted");
    Write(test.root / "payload/unlisted.bin", "extra");
    Refuse([&] { test.Run(); }, "unlisted file was removed");
    Require(fs::exists(test.root / "payload/weights.bin"),
            "failed verification removed measured data");
  }
  {
    Fixture test("changed");
    Write(test.root / "payload/weights.bin", "changed-weights");
    Refuse([&] { test.Run(); }, "changed file was removed");
  }
  {
    Fixture test("mounted");
    test.io.inspect_containers = [&] {
      return Json::array(
          {{{"id", std::string(64, 'b')},
            {"mounts", Json::array({{{"Source", test.root.string()}}})}}});
    };
    Refuse([&] { test.Run(); }, "mounted artifact was removed");
    Require(fs::exists(test.root), "mounted artifact directory disappeared");
  }
  {
    Fixture test("symlink");
    fs::remove(test.root / "payload/weights.bin");
    fs::create_symlink(test.storage / "datasets/original.txt",
                       test.root / "payload/weights.bin");
    Refuse([&] { test.Run(); }, "symbolic link was accepted for cleanup");
    Require(fs::exists(test.storage / "datasets/original.txt"),
            "symlink target was removed");
  }
  {
    Fixture test("restart");
    int inspections = 0;
    test.io.inspect_containers = [&] {
      if (++inspections == 2)
        throw std::runtime_error("Simulated interruption after verification");
      return Json::array();
    };
    Refuse([&] { test.Run(); }, "interruption did not stop cleanup");
    Require(fs::exists(test.root),
            "interrupted cleanup removed the root early");
    test.io.inspect_containers = [] { return Json::array(); };
    Write(test.root / "payload/new-file.bin", "new consumer data");
    Refuse([&] { test.Run(); }, "resumed cleanup removed a new unlisted file");
    fs::remove(test.root / "payload/new-file.bin");
    fs::remove(test.root / "payload/weights.bin");
    Require(test.Run().at("complete") && !fs::exists(test.root),
            "checked cleanup did not resume");
  }
  {
    Fixture test("path");
    test.payload["plan"]["targets"][0]["root_relative_path"] = "datasets";
    Refuse([&] { test.Run(); }, "modified plan signature was accepted");
  }
  return 0;
}
#ifdef NAIM_ARTIFACT_CLEANUP_STANDALONE
int main() { return hostd_training_artifact_cleanup_tests(); }
#endif
