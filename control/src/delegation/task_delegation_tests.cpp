#include "naim/connector/connector_relay.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/planning/node_freshness.h"
#include "naim/planning/node_snapshot_exchange.h"
#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <stdexcept>
#include <thread>

#include "task_message_binding.h"
#include "test_folder.h"

namespace {
using naim::controller::TaskDelegation;
using naim::controller::TaskDelegationError;
using Json = nlohmann::json;
using namespace std::chrono_literals;

void Expect(bool condition, const std::string &message) {
  if (!condition)
    throw std::runtime_error(message);
}
template <typename Function>
void Refuses(const std::string &code, Function function) {
  try {
    function();
  } catch (const TaskDelegationError &error) {
    Expect(error.code() == code,
           "wrong refusal: " + error.code() + ", wanted " + code);
    return;
  }
  throw std::runtime_error("missing refusal: " + code);
}

const Json Operations =
    Json::array({"llm.generate", "training.run", "worker.run",
                 "voice.transcribe", "voice.synthesize", "browsing.resolve",
                 "skills.resolve", "app.execute", "knowledge.query"});

struct Fixture {
  std::atomic<std::int64_t> now{1000000};
  std::atomic<int> calls{0};
  std::atomic<int> prepared{0};
  std::atomic<bool> busy{false};
  std::atomic<bool> block{false};
  std::atomic<bool> ready{true};
  std::map<std::string, TaskDelegation *> network;
  std::unique_ptr<TaskDelegation> a;
  std::unique_ptr<TaskDelegation> b;
  // The per-node load report the adapter attaches to the
  // capabilities response; unset -> the peer behaves as an old peer.
  std::function<Json()> peer_report;
  // The registry a (the delegating side) records accepted peer reports
  std::unique_ptr<naim::NodeLoadRegistry> loads_a;
  Json approval_a;
  Json approval_b;

  TaskDelegation::Adapter Adapter(bool empty) {
    return {[this, empty](const std::string &requested_operation) {
              Json result = Json::array();
              if (empty)
                return result;
              for (const auto &operation : Operations) {
                if (!requested_operation.empty() &&
                    operation != requested_operation)
                  continue;
                result.push_back({{"operation", operation},
                                  {"runtime", "amd-runtime"},
                                  {"backend", "rocm"},
                                  {"platform", "linux/amd64"},
                                  {"model", "verified/model"},
                                  {"available_memory_bytes", 8192},
                                  {"available_slots", busy ? 0 : 2},
                                  {"ready", ready.load()},
                                  {"prepare_allowed", true}});
              }
              return result;
            },
            [this](const Json &, const Json &,
                   const TaskDelegation::Cancelled &) { ++prepared; },
            [this](const Json &task, const Json &capability,
                   const TaskDelegation::Emit &emit,
                   const TaskDelegation::Cancelled &cancelled) {
              ++calls;
              Expect(capability.at("backend") == "rocm", "AMD backend changed");
              while (block && !cancelled())
                std::this_thread::sleep_for(1ms);
              if (cancelled())
                return Json::object();
              Expect(emit({{"delta", "first"}}), "first frame refused");
              Expect(emit({{"delta", "second"}}), "second frame refused");
              return Json{{"operation", task.at("operation")},
                          {"value", task.at("input")}};
            },
            [this] { return peer_report ? peer_report() : Json(); },
            [](int, const Json &) { return true; }};
  }

  Fixture() {
    const auto exchange = [this](const std::string &endpoint,
                                 const Json &message) {
      return network.at(endpoint)->Receive(message);
    };
    const auto clock = [this] { return now.load(); };
    loads_a = std::make_unique<naim::NodeLoadRegistry>();
    a = std::make_unique<TaskDelegation>(":memory:", Adapter(true), exchange,
                                         clock, loads_a.get());
    b = std::make_unique<TaskDelegation>(":memory:", Adapter(false), exchange,
                                         clock, nullptr);
    network["a"] = a.get();
    network["b"] = b.get();
    const Json policy = {{"send_operations", Operations},
                         {"receive_operations", Operations},
                         {"max_concurrent", 2},
                         {"max_duration_ms", 60000}};
    approval_a = {
        {"identity", a->Identity()}, {"endpoint", "a"}, {"policy", policy}};
    approval_b = {
        {"identity", b->Identity()}, {"endpoint", "b"}, {"policy", policy}};
    a->Approve(approval_b);
    b->Approve(approval_a);
  }

  Json Task(const std::string &id,
            const std::string &operation = "llm.generate") {
    return {{"id", id},
            {"operation", operation},
            {"requirements",
             {{"backend", "rocm"},
              {"platform", "linux/amd64"},
              {"model", "verified/model"},
              {"memory_bytes", 4096}}},
            {"input", {{"text", "synthetic input"}}},
            {"deadline_ms", now.load() + 30000}};
  }

  Json Wait(const std::string &owner, const std::string &id) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
      const auto result = a->Read(owner, id);
      if (result.at("phase") != "running" && result.at("phase") != "reserved")
        return result;
      std::this_thread::sleep_for(1ms);
    }
    throw std::runtime_error("task did not stop within two seconds");
  }
};

void TestMessageEnvelopeBinding() {
  using naim::controller::MatchesTaskEnvelope;
  const Json binding{{"protocol", "naim-task-delegation-v1"},
                     {"from", "fixture-sender"},
                     {"to", "fixture-receiver"},
                     {"nonce", "fixture-nonce"}};
  auto message = binding;
  message["payload"] = {{"action", "capabilities"}};
  auto envelope = binding;
  envelope["ciphertext"] = "fixture-data";

  Expect(MatchesTaskEnvelope(message, envelope),
         "matching binding fields must accept a task message");
  Expect(!MatchesTaskEnvelope(Json::array(), envelope) &&
             !MatchesTaskEnvelope(message, nullptr),
         "the task message and envelope must both be JSON objects");

  const auto non_strings =
      Json::array({nullptr, false, 1, Json::array(), Json::object()});
  for (const char *field : {"protocol", "from", "to", "nonce"}) {
    const std::string name = field;
    auto changed_message = message;
    auto changed_envelope = envelope;
    changed_message.erase(field);
    changed_envelope.erase(field);
    Expect(!MatchesTaskEnvelope(changed_message, envelope) &&
               !MatchesTaskEnvelope(message, changed_envelope) &&
               !MatchesTaskEnvelope(changed_message, changed_envelope),
           "the message and envelope must both contain " + name);

    changed_message[field] = "different";
    changed_envelope[field] = "different";
    Expect(!MatchesTaskEnvelope(changed_message, envelope) &&
               !MatchesTaskEnvelope(message, changed_envelope),
           "the message and envelope must agree on " + name);

    for (const auto &invalid : non_strings) {
      changed_message[field] = invalid;
      changed_envelope[field] = invalid;
      Expect(!MatchesTaskEnvelope(changed_message, envelope) &&
                 !MatchesTaskEnvelope(message, changed_envelope) &&
                 !MatchesTaskEnvelope(changed_message, changed_envelope),
             "the message and envelope must both use a string for " + name);
    }
  }
}

void TestAllOperationsAndAMD() {
  Fixture fixture;
  int i = 0;
  for (const auto &operation : Operations) {
    const auto id = "task-" + std::to_string(++i);
    fixture.a->Submit("user-1", 1, fixture.Task(id, operation));
    const auto result = fixture.Wait("user-1", id);
    Expect(result.at("phase") == "completed", "task family did not complete");
    Expect(result.at("result").at("operation") == operation,
           "operation changed");
    Expect(result.at("events").size() == 2, "stream frames missing");
    Expect(result.at("events")[0].at("sequence") == 1,
           "frame sequence changed");
    Expect(result.at("events")[1].at("sequence") == 2,
           "second frame sequence changed");
    Expect(fixture.a->Read("user-1", id, 2).at("events").empty(), "ACK failed");
  }
  Expect(fixture.calls == static_cast<int>(Operations.size()),
         "some families did not execute");
  fixture.ready = false;
  fixture.a->Submit("user-1", 1, fixture.Task("prepare"));
  fixture.Wait("user-1", "prepare");
  Expect(fixture.prepared == 1, "permitted preparation did not run");
}

void TestCompatibilityAndNoCapacity() {
  Fixture fixture;
  auto training = fixture.Task("vulkan-training", "training.run");
  training["requirements"]["backend"] = "vulkan";
  Refuses("unsupported_backend",
          [&] { fixture.a->Submit("user-1", 1, training); });
  auto worker = fixture.Task("vulkan-worker", "worker.run");
  worker["requirements"]["backend"] = "vulkan";
  Refuses("unsupported_backend", [&] { fixture.a->Submit("user-1", 1, worker); });
  auto task = fixture.Task("cuda-task");
  task["requirements"]["backend"] = "cuda";
  Refuses("no_capacity", [&] { fixture.a->Submit("user-1", 1, task); });
  fixture.busy = true;
  const auto start = std::chrono::steady_clock::now();
  Refuses("no_capacity",
          [&] { fixture.a->Submit("user-1", 1, fixture.Task("busy")); });
  Expect(std::chrono::steady_clock::now() - start < 1s,
         "busy task entered a wait queue");
  fixture.busy = false;
  task = fixture.Task("memory");
  task["requirements"]["memory_bytes"] = 16384;
  Refuses("no_capacity", [&] { fixture.a->Submit("user-1", 1, task); });
}

void TestAuthenticationAndReplays() {
  Fixture fixture;
  auto envelope = fixture.a->Seal(fixture.b->Identity().at("fingerprint"),
                                  {{"action", "capabilities"}});
  Expect(envelope.dump().find("synthetic input") == std::string::npos,
         "wire contains a plaintext task");
  auto tampered = envelope;
  tampered["nonce"] = naim::RandomTokenBase64(24);
  Refuses("invalid_signature", [&] { fixture.b->Receive(tampered); });
  fixture.b->Receive(envelope);
  Refuses("replayed_envelope", [&] { fixture.b->Receive(envelope); });
  envelope = fixture.a->Seal(fixture.b->Identity().at("fingerprint"),
                             {{"action", "capabilities"}});
  fixture.now += 120001;
  Refuses("expired_envelope", [&] { fixture.b->Receive(envelope); });
  fixture.b->Revoke(fixture.a->Identity().at("fingerprint"));
  Refuses("peer_not_approved", [&] { fixture.b->Receive(envelope); });
}

void TestOwnershipAndSingleExecution() {
  Fixture fixture;
  const auto task = fixture.Task("same-id");
  fixture.a->Submit("user-1", 1, task);
  fixture.a->Submit("user-1", 1, task);
  fixture.Wait("user-1", "same-id");
  Expect(fixture.calls == 1, "duplicate task was executed twice");
  auto changed = task;
  changed["input"]["text"] = "changed";
  Refuses("task_conflict", [&] { fixture.a->Submit("user-1", 1, changed); });
  Refuses("task_not_found", [&] { fixture.a->Read("user-2", "same-id"); });
  fixture.a->Submit("user-2", 2, task);
  fixture.Wait("user-2", "same-id");
  Expect(fixture.calls == 2, "different principals collided");
  auto injected = fixture.Task("headers");
  injected["headers"] = {{"Authorization", "synthetic-token"}};
  Refuses("invalid_task", [&] { fixture.a->Submit("user-1", 1, injected); });
}

void TestLimitsCancellationAndPermission() {
  Fixture fixture;
  fixture.block = true;
  fixture.a->Submit("user-1", 1, fixture.Task("first"));
  fixture.a->Submit("user-1", 1, fixture.Task("second"));
  Refuses("no_capacity",
          [&] { fixture.a->Submit("user-1", 1, fixture.Task("third")); });
  fixture.a->Cancel("user-1", "first");
  Expect(fixture.Wait("user-1", "first").at("phase") == "cancelled",
         "cancel failed");
  fixture.block = false;
  fixture.Wait("user-1", "second");
  fixture.approval_a["policy"]["receive_operations"] = Json::array();
  fixture.b->Approve(fixture.approval_a);
  Refuses("no_capacity",
          [&] { fixture.a->Submit("user-1", 1, fixture.Task("denied")); });
}

void TestLostReceiptAndConcurrentSubmission() {
  Fixture fixture;
  // Drop a response only after the receiver durably records the reservation.
  auto receiver = fixture.b.get();
  // The first exchange is discovery. Deliver it, then drop the reservation.
  std::atomic<int> number{0};
  fixture.a = std::make_unique<TaskDelegation>(
      ":memory:", fixture.Adapter(true),
      [receiver, &number](const std::string &, const Json &envelope) {
        const auto response = receiver->Receive(envelope);
        if (++number == 2)
          throw std::runtime_error("synthetic reservation reply loss");
        return response;
      },
      [&fixture] { return fixture.now.load(); });
  fixture.approval_a["identity"] = fixture.a->Identity();
  fixture.a->Approve(fixture.approval_b);
  fixture.b->Approve(fixture.approval_a);
  const auto request = fixture.Task("lost-receipt");
  Expect(fixture.a->Submit("user-1", 1, request).at("phase") == "uncertain",
         "lost receipt incorrectly reported success");
  Expect(fixture.Wait("user-1", "lost-receipt").at("phase") == "completed",
         "lost receipt did not recover through the original peer");
  Expect(fixture.calls == 1, "receipt recovery executed a duplicate");

  const auto concurrent = fixture.Task("concurrent");
  std::exception_ptr first_error, second_error;
  std::thread first([&] {
    try {
      fixture.a->Submit("user-1", 1, concurrent);
    } catch (...) {
      first_error = std::current_exception();
    }
  });
  std::thread second([&] {
    try {
      fixture.a->Submit("user-1", 1, concurrent);
    } catch (...) {
      second_error = std::current_exception();
    }
  });
  first.join();
  second.join();
  if (first_error)
    std::rethrow_exception(first_error);
  if (second_error)
    std::rethrow_exception(second_error);
  fixture.Wait("user-1", "concurrent");
  Expect(fixture.calls == 2, "concurrent submission executed a duplicate");
}

void TestCancellationAfterLostReceipt() {
  Fixture fixture;
  auto receiver = fixture.b.get();
  std::atomic<int> number{0};
  fixture.a = std::make_unique<TaskDelegation>(
      ":memory:", fixture.Adapter(true),
      [receiver, &number](const std::string &, const Json &envelope) {
        const int call = ++number;
        if (call == 3)
          throw std::runtime_error("synthetic cancellation loss");
        const auto response = receiver->Receive(envelope);
        if (call == 2)
          throw std::runtime_error("synthetic reservation receipt loss");
        return response;
      },
      [&fixture] { return fixture.now.load(); });
  fixture.approval_a["identity"] = fixture.a->Identity();
  fixture.a->Approve(fixture.approval_b);
  fixture.b->Approve(fixture.approval_a);
  Expect(fixture.a->Submit("user-1", 1, fixture.Task("cancel-lost")).at("phase") ==
             "uncertain",
         "reservation loss was not retained");
  bool lost = false;
  try {
    fixture.a->Cancel("user-1", "cancel-lost");
  } catch (const std::runtime_error &) {
    lost = true;
  }
  Expect(lost, "cancellation loss fixture did not run");
  Expect(fixture.a->Read("user-1", "cancel-lost").at("phase") == "cancelled",
         "cancelled reservation was started during receipt recovery");
  Expect(fixture.calls == 0, "cancelled reserved work was executed");
}

void TestUnknownExecutionReconciliation() {
  Fixture fixture;
  auto adapter = fixture.Adapter(false);
  adapter.execute = [](const Json &, const Json &, const TaskDelegation::Emit &,
                       const TaskDelegation::Cancelled &) -> Json {
    throw TaskDelegationError("executor_state_unknown",
                              "Synthetic unknown outcome.");
  };
  TaskDelegation local(":memory:", adapter, {},
                       [&fixture] { return fixture.now.load(); });
  const auto task = fixture.Task("unknown");
  local.Submit("user-1", 1, task);
  Json state;
  for (int step = 0; step < 1000; ++step) {
    state = local.Read("user-1", "unknown");
    if (state.at("phase") == "interrupted")
      break;
    std::this_thread::sleep_for(1ms);
  }
  Expect(state.at("phase") == "interrupted",
         "unknown execution released its reservation");
  Expect(local.Interrupted().size() == 1, "interrupted work was not listed");
  const auto id = state.at("id").get<std::string>();
  Expect(local.ConfirmStopped("local", id, "user-1").at("phase") == "failed",
         "confirmed backend stop did not release the reservation");
  Expect(local.Interrupted().empty(), "confirmed work remained interrupted");
  Refuses("reconciliation_denied",
          [&] { local.ConfirmStopped("local", id, "user-1"); });
}

void TestOutboundPolicyAfterBadCursor() {
  Fixture fixture;
  fixture.approval_b["policy"]["max_concurrent"] = 1;
  fixture.a->Approve(fixture.approval_b);
  fixture.block = true;
  fixture.a->Submit("user-1", 1, fixture.Task("policy-first"));
  Refuses("invalid_cursor",
          [&] { fixture.a->Read("user-1", "policy-first", 999); });
  Refuses("no_capacity",
          [&] { fixture.a->Submit("user-1", 1, fixture.Task("policy-second")); });
  Expect(fixture.a->Read("user-1", "policy-first").at("phase") == "running",
         "an invalid cursor changed the execution state");
  fixture.a->Cancel("user-1", "policy-first");
  fixture.Wait("user-1", "policy-first");
  fixture.block = false;
  fixture.a->Submit("user-1", 1, fixture.Task("policy-second"));
  Expect(fixture.Wait("user-1", "policy-second").at("phase") == "completed",
         "confirmed cancellation did not release send policy capacity");
}

void TestOpaqueRelay() {
  Fixture fixture;
  const auto identity_a = fixture.a->Identity();
  const auto identity_b = fixture.b->Identity();
  const auto route = [](const Json &identity, int port) {
    return Json{{"fingerprint", identity.at("fingerprint")},
                {"public_key_base64", identity.at("public_key_base64")},
                {"endpoint", "http://127.0.0.1:" + std::to_string(port)}};
  };
  int deliveries = 0;
  naim::connector_server::ConnectorRelay relay(
      Json::array({route(identity_a, 19001), route(identity_b, 19002)}), "", 16,
      [&fixture, &deliveries](const std::string &endpoint,
                              const Json &envelope) {
        Expect(endpoint == "http://127.0.0.1:19002",
               "relay destination was not pinned");
        ++deliveries;
        return fixture.b->Receive(envelope);
      });
  const auto envelope = fixture.a->Seal(identity_b.at("fingerprint"),
                                        {{"action", "capabilities"}});
  const auto response = relay.Forward(envelope);
  Expect(response.at("from") == identity_b.at("fingerprint"),
         "relay changed sender");
  Expect(deliveries == 1, "relay did not deliver the sealed request");
  auto forged = envelope;
  forged["from"] = identity_b.at("fingerprint");
  forged["to"] = identity_a.at("fingerprint");
  bool refused = false;
  try {
    relay.Forward(forged);
  } catch (const std::invalid_argument &) {
    refused = true;
  }
  Expect(refused && deliveries == 1, "relay forwarded a forged node identity");
}

void TestOwnerTaskJournal() {
  Fixture fixture;
  Expect(fixture.a->List("user-1").is_array(), "journal view is not an array");
  Expect(fixture.a->List("user-1").empty(), "fresh journal is not empty");
  fixture.a->Submit("user-1", 1, fixture.Task("journal-remote"));
  fixture.Wait("user-1", "journal-remote");
  fixture.b->Submit("user-1", 1, fixture.Task("journal-local", "worker.run"));
  // Local execution continues on a worker thread and the outbound receipt
  // refreshes through Read, so wait for the terminal phase there.
  const auto holder_deadline = std::chrono::steady_clock::now() + 2s;
  Json holder_state;
  while (std::chrono::steady_clock::now() < holder_deadline) {
    holder_state = fixture.b->Read("user-1", "journal-local");
    if (holder_state.at("phase") != "running" &&
        holder_state.at("phase") != "reserved")
      break;
    std::this_thread::sleep_for(1ms);
  }
  Expect(holder_state.at("phase") == "completed",
         "holder task did not complete");
  const auto holder = fixture.b->List("user-1");
  const auto journal = fixture.a->List("user-1");
  Expect(journal.size() == 1, "delegated task missing from journal");
  const auto remote = journal[0];
  Expect(remote.at("id") == "journal-remote", "journal task id changed");
  Expect(remote.at("operation") == "llm.generate", "journal lost operation");
  Expect(remote.at("peer") == fixture.b->Identity().at("fingerprint"),
         "journal lost the executor fingerprint");
  Expect(remote.at("phase") == "completed", "journal phase is stale");
  Expect(remote.at("updated").is_number_integer(), "journal lost timestamp");
  Expect(holder.size() == 1, "holder journal is not owner-scoped");
  Expect(holder[0].at("peer") == "local", "holder journal peer changed");
  Expect(holder[0].at("operation") == "worker.run", "holder operation changed");
  Expect(holder[0].at("phase") == "completed", "holder phase is stale");
  Expect(fixture.a->List("user-2").empty(), "journal leaked across owners");
  Refuses("invalid_identifier", [&] { fixture.a->List("bad owner"); });
}

void TestDeadlineAndPersistence() {
  Fixture fixture;
  fixture.block = true;
  fixture.a->Submit("user-1", 1, fixture.Task("deadline"));
  fixture.now += 30001;
  Expect(fixture.Wait("user-1", "deadline").at("phase") == "cancelled",
         "expired task did not cancel");
  const auto file =
      std::filesystem::temp_directory_path() /
      ("naim-task-journal-" +
       naim::ComputeSha256Hex(naim::RandomTokenBase64(16)).substr(0, 16));
  Json identity;
  {
    TaskDelegation saved(file.string(), fixture.Adapter(false), {},
                         [&fixture] { return fixture.now.load(); });
    identity = saved.Identity();
    fixture.block = false;
    saved.Submit("owner", 1, fixture.Task("durable"));
    for (int step = 0; step < 1000; ++step) {
      if (saved.Read("owner", "durable").at("phase") == "completed")
        break;
      std::this_thread::sleep_for(1ms);
    }
  }
  {
    TaskDelegation restored(file.string(), fixture.Adapter(false), {},
                            [&fixture] { return fixture.now.load(); });
    Expect(restored.Identity() == identity,
           "controller identity changed on restart");
    Expect(restored.Read("owner", "durable").at("phase") == "completed",
           "completed receipt was lost on restart");
  }
  std::filesystem::remove(file);
}
void TestLocalReservationRechecksPermissionOnRecovery() {
  Fixture fixture;
  const TestFolder folder{"delegation-recovery-permission"};
  const auto clock = [&fixture] { return fixture.now.load(); };
  for (const bool still_permitted : {true, false}) {
    const auto file =
        (folder.path / (still_permitted ? "allowed.sqlite" : "denied.sqlite")).string();
    auto adapter = fixture.Adapter(false);
    const auto capabilities = adapter.capabilities;
    adapter.capabilities = [capabilities](const std::string &operation) {
      const auto allowed = capabilities(operation).at(0);
      auto restricted = allowed;
      restricted["runtime"] = "restricted-runtime";
      return Json::array({restricted, allowed});
    };
    int checks = 0;
    adapter.permits = [&](int user_id, const Json &capability) {
      Expect(user_id == 7, "the permission check must use the authenticated user");
      if (capability.at("runtime") == "restricted-runtime")
        return false;
      if (++checks == 2) {
        throw std::runtime_error("test dispatch interruption");
      }
      return true;
    };
    {
      TaskDelegation service(file, std::move(adapter), {}, clock);
      bool interrupted = false;
      try {
        service.Submit("user-7", 7, fixture.Task("recover"));
      } catch (const std::runtime_error &error) {
        interrupted = std::string(error.what()) == "test dispatch interruption";
      }
      Expect(interrupted, "the test must interrupt dispatch after reservation");
    }

    auto restored_adapter = fixture.Adapter(false);
    const int calls_before = fixture.calls.load();
    restored_adapter.permits = [still_permitted](int user_id, const Json &capability) {
      Expect(user_id == 7, "the reservation must keep its authenticated user after restart");
      Expect(capability.at("runtime") == "amd-runtime",
             "the reservation must select the permitted compatible executor");
      return still_permitted;
    };
    TaskDelegation service(file, std::move(restored_adapter), {}, clock);
    auto state = service.Read("user-7", "recover");
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (state.at("phase") == "running" &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
      state = service.Read("user-7", "recover");
    }
    Expect(state.at("phase") == (still_permitted ? "completed" : "failed"),
           "reservation recovery must apply the current permission");
    Expect(fixture.calls == calls_before + (still_permitted ? 1 : 0),
           "reservation recovery must execute only work that remains permitted");
    if (!still_permitted) {
      Expect(state.at("result").at("error").at("code") == "executor_denied",
             "a denied reservation must record the reason");
    }
  }
}

void TestLegacyOutboundMigration() {
  Fixture fixture;
  const auto file =
      std::filesystem::temp_directory_path() /
      ("naim-legacy-journal-" +
       naim::ComputeSha256Hex(naim::RandomTokenBase64(16)).substr(0, 16));
  struct Cleanup {
    std::filesystem::path file;
    ~Cleanup() { std::filesystem::remove(file); }
  } cleanup{file};
  Json identity;
  {
    TaskDelegation saved(file.string(), fixture.Adapter(false), {});
    identity = saved.Identity();
  }
  for (const bool has_failed_migration : {false, true}) {
    sqlite3 *raw = nullptr;
    Expect(sqlite3_open(file.string().c_str(), &raw) == SQLITE_OK,
           "cannot open legacy journal fixture");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    const auto exec = [&](const char *sql) {
      Expect(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr) ==
                 SQLITE_OK,
             "cannot prepare legacy journal schema");
    };
    exec("DROP TABLE outbound; CREATE TABLE outbound("
         "owner TEXT NOT NULL,id TEXT NOT NULL,digest TEXT NOT NULL,"
         "peer TEXT NOT NULL,state TEXT NOT NULL,updated INTEGER NOT NULL,"
         "cancelled INTEGER NOT NULL DEFAULT 0,PRIMARY KEY(owner,id));"
         "INSERT INTO outbound VALUES('owner','legacy','digest','',"
         "'{\"phase\":\"completed\"}',42,0);");
    if (has_failed_migration)
      exec("ALTER TABLE outbound ADD COLUMN TEXT NOT NULL DEFAULT '';");
    db.reset();
    for (int restart = 0; restart < 2; ++restart) {
      TaskDelegation restored(file.string(), fixture.Adapter(false), {});
      Expect(restored.Identity() == identity,
             "legacy upgrade changed the controller identity");
      Expect(restored.Read("owner", "legacy").at("phase") == "completed",
             "legacy upgrade changed the completed task receipt");
    }
    Expect(sqlite3_open(file.string().c_str(), &raw) == SQLITE_OK,
           "cannot inspect migrated journal fixture");
    db.reset(raw);
    sqlite3_stmt *statement = nullptr;
    Expect(sqlite3_prepare_v2(
               db.get(),
               "SELECT operation,digest,peer,updated,cancelled FROM outbound "
               "WHERE owner='owner' AND id='legacy'",
               -1, &statement, nullptr) == SQLITE_OK,
           "the legacy journal did not add operation");
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> row(
        statement, sqlite3_finalize);
    Expect(sqlite3_step(row.get()) == SQLITE_ROW &&
               std::string(reinterpret_cast<const char *>(
                               sqlite3_column_text(row.get(), 0)))
                   .empty() &&
               std::string(reinterpret_cast<const char *>(
                   sqlite3_column_text(row.get(), 1))) == "digest" &&
               std::string(reinterpret_cast<const char *>(
                               sqlite3_column_text(row.get(), 2)))
                   .empty() &&
               sqlite3_column_int(row.get(), 3) == 42 &&
               sqlite3_column_int(row.get(), 4) == 0,
           "the legacy migration changed retained outbound data");
  }
}

// Build a serialized self-report for the given controller identity.
Json MakePeerReport(const std::string &controller, double cpu, double gpu,
                    double disk, std::int64_t observed, int version = 1) {
  naim::PeerNodeLoadReport report;
  report.protocol_version = version;
  report.controller_name = controller;
  naim::PeerNodeLoad load;
  load.node_name = controller;
  load.cpu = cpu;
  load.gpu = gpu;
  load.disk = disk;
  load.min = std::min({cpu, gpu, disk});
  load.max = std::max({cpu, gpu, disk});
  load.observed_at_ms = observed;
  report.nodes.push_back(load);
  return naim::SerializePeerNodeLoadReport(report);
}

void TestPeerNodeLoadExchange() {
  // new peer <-> new controller: b's self-report is recorded in a's
  // registry and the task still completes (the additive field never
  // changes the legacy flow).
  Fixture fixture;
  const auto b_name = fixture.b->Identity().at("fingerprint").get<std::string>();
  fixture.peer_report = [&fixture, b_name] {
    return MakePeerReport(b_name, 0.25, 0.5, 0.125, fixture.now.load());
  };
  fixture.a->Submit("user-1", 1, fixture.Task("exchange"));
  const auto result = fixture.Wait("user-1", "exchange");
  Expect(result.at("phase") == "completed", "delegation with report completes");
  const auto recorded = fixture.loads_a->Snapshot(b_name, fixture.now.load());
  Expect(recorded.has_value(), "the accepted report was recorded");
  Expect(recorded->cpu == 0.25 && recorded->gpu == 0.5 &&
             recorded->disk == 0.125,
         "the peer's self-reported load was stored");
  Expect(recorded->observed_at_ms == fixture.now.load(), "peer clock stamp kept");
  Expect(!recorded->stale, "a fresh report is not stale");
  fixture.a->SetPlanningNameResolver([](const std::string &) { return "other"; });
  fixture.peer_report = [&fixture, b_name] {
    return MakePeerReport(b_name, 0.9, 0.5, 0.125, fixture.now.load() + 1);
  };
  fixture.a->Submit("user-1", 1, fixture.Task("wrong-node"));
  Expect(fixture.Wait("user-1", "wrong-node").at("phase") == "completed",
         "a rejected report does not stop delegation");
  const auto preserved = fixture.loads_a->Snapshot(b_name, fixture.now.load());
  Expect(preserved && preserved->cpu == 0.25,
         "a report cannot replace another configured node's load");
}

void TestOldPeerControllerLevelFallback() {
  // old peer: no node_load_report field at all -> the consumer keeps its
  // controller-level fallback (available_slots) and records nothing.
  Fixture fixture;
  fixture.a->Submit("user-1", 1, fixture.Task("legacy"));
  const auto result = fixture.Wait("user-1", "legacy");
  Expect(result.at("phase") == "completed", "legacy peer still delegates");
  const auto b_name = fixture.b->Identity().at("fingerprint").get<std::string>();
  Expect(!fixture.loads_a->Snapshot(b_name, fixture.now.load()).has_value(),
         "no report field -> nothing recorded");
}

void TestMalformedPeerReportDropped() {
  Fixture fixture;
  fixture.peer_report = [] { return Json("not an object"); };
  fixture.a->Submit("user-1", 1, fixture.Task("malformed"));
  const auto result = fixture.Wait("user-1", "malformed");
  Expect(result.at("phase") == "completed",
         "a malformed report never blocks delegation");
  const auto b_name = fixture.b->Identity().at("fingerprint").get<std::string>();
  Expect(!fixture.loads_a->Snapshot(b_name, fixture.now.load()).has_value(),
         "a malformed report is never trusted");
}

void TestInvalidPeerLoadRejected() {
  Fixture fixture;
  const auto b_name = fixture.b->Identity().at("fingerprint").get<std::string>();
  fixture.peer_report = [&fixture, b_name] {
    return MakePeerReport(b_name, 2.0, 0.0, 0.0, fixture.now.load());
  };
  fixture.a->Submit("user-1", 1, fixture.Task("badload"));
  const auto result = fixture.Wait("user-1", "badload");
  Expect(result.at("phase") == "completed",
         "an out-of-range claim never blocks delegation");
  Expect(!fixture.loads_a->Snapshot(b_name, fixture.now.load()).has_value(),
         "an out-of-range claim is rejected, never trusted");
}

void TestUnsupportedPeerReportVersionRejected() {
  Fixture fixture;
  const auto b_name = fixture.b->Identity().at("fingerprint").get<std::string>();
  fixture.peer_report = [&fixture, b_name] {
    return MakePeerReport(b_name, 0.1, 0.1, 0.1, fixture.now.load(),
                          /*version=*/2);
  };
  fixture.a->Submit("user-1", 1, fixture.Task("version"));
  const auto result = fixture.Wait("user-1", "version");
  Expect(result.at("phase") == "completed",
         "a version mismatch never blocks delegation");
  Expect(!fixture.loads_a->Snapshot(b_name, fixture.now.load()).has_value(),
         "an unsupported version rejects the whole report");
}

void TestOldConsumerIgnoresReport() {
  // A consumer without a registry (old behavior) tolerates the additive
  // field: it ignores it and the legacy flow works unchanged.
  Fixture fixture;
  const auto b_name = fixture.b->Identity().at("fingerprint").get<std::string>();
  fixture.peer_report = [&fixture, b_name] {
    return MakePeerReport(b_name, 0.2, 0.3, 0.1, fixture.now.load());
  };
  const auto exchange = [&fixture](const std::string &endpoint,
                                   const Json &message) {
    return fixture.network.at(endpoint)->Receive(message);
  };
  const auto clock = [&fixture] { return fixture.now.load(); };
  TaskDelegation delegator(":memory:", fixture.Adapter(false), exchange, clock,
                           /*peer_loads=*/nullptr);
  const Json policy = {{"send_operations", Operations},
                       {"receive_operations", Operations},
                       {"max_concurrent", 2},
                       {"max_duration_ms", 60000}};
  fixture.b->Approve({{"identity", delegator.Identity()},
                      {"endpoint", "delegator"},
                      {"policy", policy}});
  delegator.Approve({{"identity", fixture.b->Identity()},
                     {"endpoint", "b"},
                     {"policy", policy}});
  delegator.Submit("user-1", 1, fixture.Task("old-consumer"));
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  Json result;
  while (std::chrono::steady_clock::now() < deadline) {
    result = delegator.Read("user-1", "old-consumer");
    if (result.at("phase") != "running" && result.at("phase") != "reserved")
      break;
    std::this_thread::sleep_for(1ms);
  }
  Expect(result.at("phase") == "completed",
         "an old consumer ignores the additive field and delegates");
}

} // namespace

void TestPeerReportForeignIdentityDropped() {
  // A report that names another controller than the calling peer is dropped:
  // an approved controller cannot claim another controller's load.
  Fixture fixture;
  const auto b_name =
      fixture.b->Identity().at("fingerprint").get<std::string>();
  const std::string foreign(64, 'f');
  Expect(foreign != b_name, "the test identity differs from b's fingerprint");
  fixture.peer_report = [&] {
    return MakePeerReport(foreign, 0.25, 0.5, 0.125, fixture.now.load());
  };
  fixture.a->Submit("user-1", 1, fixture.Task("foreign"));
  const auto result = fixture.Wait("user-1", "foreign");
  Expect(result.at("phase") == "completed",
         "a foreign-identity report never blocks delegation");
  Expect(!fixture.loads_a->Snapshot(foreign, fixture.now.load()).has_value(),
         "the foreign report is dropped");
  Expect(!fixture.loads_a->Snapshot(b_name, fixture.now.load()).has_value(),
         "nothing is recorded under b either");
  std::cout << "ok: peer-report-foreign-identity-dropped\n";
}

int task_delegation_tests() {
  TestMessageEnvelopeBinding();
  TestAllOperationsAndAMD();
  TestCompatibilityAndNoCapacity();
  TestAuthenticationAndReplays();
  TestOwnershipAndSingleExecution();
  TestLimitsCancellationAndPermission();
  TestLostReceiptAndConcurrentSubmission();
  TestCancellationAfterLostReceipt();
  TestUnknownExecutionReconciliation();
  TestOutboundPolicyAfterBadCursor();
  TestOpaqueRelay();
  TestOwnerTaskJournal();
  TestDeadlineAndPersistence();
  TestLocalReservationRechecksPermissionOnRecovery();
  TestLegacyOutboundMigration();
  TestPeerNodeLoadExchange();
  TestOldPeerControllerLevelFallback();
  TestMalformedPeerReportDropped();
  TestInvalidPeerLoadRejected();
  TestUnsupportedPeerReportVersionRejected();
  TestOldConsumerIgnoresReport();
  TestPeerReportForeignIdentityDropped();
  std::cout << "Task delegation: 22 suites passed\n";
  return 0;
}
