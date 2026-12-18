#include "naim/control/training/training_controller_link.h"
#include "naim/control/training/training_controller_transport.h"
#include "naim/security/crypto_utils.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <thread>
#include <vector>

int training_controller_link_tests() {
  using naim::controller::TrainingControllerEndpoint;
  using naim::controller::TrainingControllerLink;
  using Json = nlohmann::json;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-controller-link-check-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  std::atomic<std::int64_t> now{1000000};
  const auto clock = [&] { return now.load(); };
  const auto check = [](bool value, const char *message) {
    if (!value)
      throw std::runtime_error(message);
  };
  const auto rejects = [&](auto operation, const char *message) {
    bool rejected = false;
    try {
      operation();
    } catch (const std::exception &) {
      rejected = true;
    }
    check(rejected, message);
  };
  const auto approval = [](const Json &identity, const std::string &name,
                           bool send) {
    return Json{
        {"identity", identity},
        {"name", name},
        {"endpoint", "https://example.invalid/naim"},
        {"policy",
         {{"send_checks", send},
          {"receive_checks", !send},
          {"max_gpu_ms", 600000},
          {"max_gpus", 1},
          {"nodes", Json::array({"target-node"})},
          {"runtimes",
           Json::array({{{"action", "evaluate"},
                         {"platform", "linux/arm64"},
                         {"executor", "fixture-check"},
                         {"operation", "evaluate"},
                         {"image", "example.invalid/evaluation@sha256:" +
                                       std::string(64, 'a')}}})}}}};
  };
  try {
    check(TrainingControllerEndpoint("https://example.invalid/naim/") ==
                  "https://example.invalid/naim" &&
              TrainingControllerEndpoint("http://[::1]:18084/") ==
                  "http://[::1]:18084",
          "controller URL parsing lost a base path or IPv6 address");
    for (const auto *invalid :
         {"file:///tmp/private", "https://user:password@example.invalid",
          "https://example.invalid?token=value",
          "http://example.invalid:99999"})
      rejects([&] { TrainingControllerEndpoint(invalid); },
              "an unsafe controller address was accepted");
    TrainingControllerLink first((root / "first.sqlite").string(), clock);
    TrainingControllerLink second((root / "second.sqlite").string(), clock);
    const auto alias = root / "linked-database.sqlite";
    std::filesystem::create_symlink(root / "first.sqlite", alias);
    rejects([&] { TrainingControllerLink linked(alias.string(), clock); },
            "a linked database file could hold a controller signing key");
    const auto first_identity = first.PublicIdentity();
    const auto second_identity = second.PublicIdentity();
    const std::string first_id = first_identity.at("fingerprint");
    const std::string second_id = second_identity.at("fingerprint");
    check(first_id != second_id && first_identity.size() == 3,
          "controllers share a key or export private identity fields");
    {
      TrainingControllerLink restarted((root / "first.sqlite").string(), clock);
      check(restarted.PublicIdentity() == first_identity,
            "controller identity changed after restart");
    }
    rejects([&] { first.Seal(second_id, {{"action", "poll"}}); },
            "an unapproved controller received a sealed request");
    auto second_approval = approval(second_identity, "Second controller", true);
    auto dirty = second_approval;
    dirty["private_key"] = "private-field-must-not-be-public";
    dirty["identity"]["private_key"] = dirty.at("private_key");
    dirty["policy"]["private_key"] = dirty.at("private_key");
    dirty["policy"]["runtimes"][0]["private_key"] = dirty.at("private_key");
    check(first.Approve(dirty, "local-cli")
                  .dump()
                  .find("private-field-must-not-be-public") ==
              std::string::npos,
          "imported private fields entered public approval metadata");
    auto request =
        first.Seal(second_id, {{"action", "poll"},
                               {"reference", "private-model-reference"}});
    check(request.dump().find("private-model-reference") == std::string::npos,
          "the controller link sent a plaintext model reference");
    rejects([&] { second.Open(request); },
            "one-sided approval permitted an incoming request");
    second.Approve(approval(first_identity, "First controller", false),
                   "local-cli");
    auto changed = request;
    changed["to"] = first_id;
    rejects([&] { second.Open(changed); },
            "a message for another destination was accepted");
    changed = request;
    changed["nonce"] = naim::RandomTokenBase64(24);
    rejects([&] { second.Open(changed); },
            "a changed nonce passed signature validation");
    changed = request;
    changed["ciphertext"] = naim::RandomTokenBase64(80);
    rejects([&] { second.Open(changed); },
            "changed ciphertext passed signature validation");
    const auto opened = second.Open(request);
    check(opened.at("payload").at("reference") == "private-model-reference" &&
              opened.at("peer").at("identity") == first_identity,
          "the sealed request lost its payload or authenticated peer");
    rejects([&] { second.Open(request); }, "a request was applied twice");
    {
      TrainingControllerLink restarted((root / "second.sqlite").string(),
                                       clock);
      rejects([&] { restarted.Open(request); }, "restart lost consumed nonces");
    }
    const auto response =
        second.Seal(first_id, {{"ok", true}}, request.at("nonce"));
    rejects([&] { first.Open(response); },
            "a response could be used as a new request");
    rejects([&] { first.Open(response, naim::RandomTokenBase64(24)); },
            "a response could answer another request");
    check(first.Open(response, request.at("nonce")).at("payload").at("ok") ==
              true,
          "the signed response did not bind to its request");
    rejects([&] { first.Open(response, request.at("nonce")); },
            "a response was replayed");
    auto expired = first.Seal(second_id, {{"action", "poll"}});
    now += 60001;
    rejects([&] { second.Open(expired); }, "an expired request was accepted");
    now -= 60001;

    // Each handler uses a separate database connection. Only one can consume
    // this nonce, including requests delivered at the same time.
    const auto concurrent_request = first.Seal(second_id, {{"action", "poll"}});
    std::atomic<int> accepted{0};
    std::vector<std::thread> threads;
    for (int index = 0; index < 8; ++index)
      threads.emplace_back([&] {
        try {
          TrainingControllerLink receiver((root / "second.sqlite").string(),
                                          clock);
          receiver.Open(concurrent_request);
          ++accepted;
        } catch (const std::exception &) {
        }
      });
    for (auto &thread : threads)
      thread.join();
    check(accepted == 1, "concurrent replay protection was not atomic");

    for (const auto &mutation :
         {"training", "mutable-image", "wrong-key", "url-credentials",
          "unbounded-time", "duplicate-nodes"}) {
      auto invalid = second_approval;
      const std::string mode = mutation;
      if (mode == "training")
        invalid["policy"]["runtimes"][0]["action"] = "train";
      if (mode == "mutable-image")
        invalid["policy"]["runtimes"][0]["image"] =
            "example.invalid/image:latest";
      if (mode == "wrong-key")
        invalid["identity"]["fingerprint"] = std::string(64, 'b');
      if (mode == "url-credentials")
        invalid["endpoint"] = "https://user:password@example.invalid";
      if (mode == "unbounded-time")
        invalid["policy"]["max_gpu_ms"] = 86400001;
      if (mode == "duplicate-nodes")
        invalid["policy"]["nodes"].push_back("target-node");
      rejects([&] { first.Approve(invalid, "local-cli"); },
              "an invalid approval changed controller trust");
      check(first.Peer(second_id) == second_approval,
            "a rejected policy changed the existing approval");
    }
    rejects(
        [&] {
          first.Approve(approval(first_identity, "Self", true), "local-cli");
        },
        "a controller approved its own identity as another controller");
    const auto after_revoke = second.Seal(first_id, {{"action", "poll"}});
    first.Revoke(second_id, "local-cli");
    rejects([&] { first.Seal(second_id, {{"action", "poll"}}); },
            "revocation permitted an outgoing request");
    rejects([&] { first.Open(after_revoke); },
            "revocation permitted an incoming request");
    check(first.Peers().size() == 1 &&
              !first.Peers()[0].at("active").get<bool>(),
          "revocation deleted trust history or left the link active");
    first.Approve(second_approval, "local-cli");
    check(first.Peer(second_id) == second_approval,
          "an explicit new approval could not restore trust");
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  return 0;
}
