// Unit tests for ControllerConnectorService::StageDelegatedPlanMeta — the
// receive-side staging entry that turns a plan-meta bundle from the pair
// node into local state on the FREE node (the "B" in the delegation flow):
//   * a fresh bundle CREATES the plane: desired state + planes row
//     (state=stopped — staged, NOT started) + delegated_from attribution +
//     a 'delegated-created' event + model download enqueued under
//     delegated/<sender>/<plane>/ (skipped when the bundle has no models);
//   * re-staging an IDENTICAL bundle is a no-op on the data (changed=false,
//     generation frozen, 'delegated plan meta unchanged' event) — this
//     idempotency is what makes repeated pair beats / reconnect replays safe;
//   * a CHANGED bundle bumps the generation and rewrites the state;
//   * equality for delegation compares the plan's functional sections
//     (inference/instances/nodes/...), so metadata-only drift (control_root)
//     must NOT count as a change;
//   * malformed bundles (empty name, non-object payload, missing/corrupt
//     desired state, envelope/state name mismatch) throw and stage nothing.
//
// Hermetic: temp-dir SQLite DBs only. The base-service ctor side effect
// (resolvePing) is no-oped; StageDelegatedPlanMeta never touches the network
// (model downloads are only ENQUEUED as DB jobs, and these fixtures carry no
// model sources at all, so even the enqueue is skipped).
#include <app/controller_connector_service.h>

#include <naim/state/demo_state.h>
#include <naim/state/models.h>
#include <naim/state/sqlite_store.h>
#include <naim/state/state_json.h>

#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>

namespace {

namespace fs = std::filesystem;

using naim::controller::ControllerConnectorService;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectThrows(const std::function<void()>& action,
                  const std::string& expected_fragment) {
  try {
    action();
  } catch (const std::exception& error) {
    if (expected_fragment.empty() ||
        std::string(error.what()).find(expected_fragment) == std::string::npos) {
      throw std::runtime_error("thrown error does not mention '" +
                               expected_fragment + "' but was: " + error.what());
    }
    return;
  }
  throw std::runtime_error("expected an error mentioning '" + expected_fragment +
                           "' but nothing was thrown");
}

// The staging service under test: a real ControllerConnectorService (public
// StageDelegatedPlanMeta) whose only ctor side effect, the connector ping,
// is no-oped so no network/DB setup happens at construction.
class StageProbeService : public ControllerConnectorService {
public:
  explicit StageProbeService(const std::string& db_path)
      : ControllerConnectorService(db_path, "127.0.0.1", "node-stage-probe", 1, 2) {}

protected:
  void resolvePing() override {}  // ctor seam: no connector ping in tests
};

std::string TempDbPath(const std::string& test_name) {
  const auto root = fs::temp_directory_path() / "naim-delegation-stage-meta-tests";
  fs::create_directories(root);
  return (root / (test_name + ".sqlite")).string();
}

// Valid desired state for staging fixtures: the v2 deserializer requires a
// non-empty topology.nodes plus consistent placement, so reuse the proven
// demo topology and rename the plane consistently (same approach as the
// receive-path tests in connector_server_tests). No model sources, so
// staging enqueues no downloads.
void RenameDemoPlaneForTest(naim::DesiredState& state, const std::string& plane_name) {
  const std::string shared_disk = "plane-" + plane_name + "-shared";
  state.plane_name = plane_name;
  state.plane_shared_disk_name = shared_disk;
  state.control_root = "/naim/shared/control/" + plane_name;
  for (auto& disk : state.disks) {
    disk.plane_name = plane_name;
    if (disk.kind == naim::DiskKind::PlaneShared) {
      disk.name = shared_disk;
      if (disk.owner_name == "alpha") {
        disk.owner_name = plane_name;
      }
    }
  }
  for (auto& instance : state.instances) {
    instance.plane_name = plane_name;
    if (instance.shared_disk_name == "plane-alpha-shared") {
      instance.shared_disk_name = shared_disk;
    }
    if (auto it = instance.environment.find("NAIM_PLANE_NAME");
        it != instance.environment.end()) {
      it->second = plane_name;
    }
    if (auto it = instance.environment.find("NAIM_CONTROL_ROOT");
        it != instance.environment.end()) {
      it->second = state.control_root;
    }
    if (auto it = instance.labels.find("naim.plane"); it != instance.labels.end()) {
      it->second = plane_name;
    }
  }
}

naim::DesiredState MakeBaseState(const std::string& plane_name) {
  naim::DesiredState state = naim::BuildDemoState();
  RenameDemoPlaneForTest(state, plane_name);
  return state;
}

// Build a migration bundle the way the send side (resolvePlanMetaData)
// produces it: desired_state_v2 is the serialized state (object form is
// accepted by the deserializer), plus the generation counter.
nlohmann::json MakeBundle(const naim::DesiredState& state, int generation) {
  nlohmann::json bundle = nlohmann::json::object();
  bundle["desired_state_v2"] =
      nlohmann::json::parse(naim::SerializeDesiredStateV2Json(state));
  bundle["desired_generation"] = generation;
  return bundle;
}

// (naim::ControllerStore is non-copyable and non-movable, so each test
// declares its own store in scope.)

// 1. A fresh bundle creates the local plane exactly as the real receive path
//    requires: desired state stored, planes row created in 'stopped' state
//    (staged, NOT started), delegated_from attributed to the sender, a
//    'delegated-created' event appended, and the generation set to
//    max(stored, bundle) + 1. Without model sources the download report is
//    'skipped' (hermetic — the real download is covered by the integration
//    test that downloads a real model over HTTP).
void TestStageCreatesPlaneAndAttributesSender() {
  const std::string db_path = TempDbPath("stage-create");
  const std::string plane = "plane-sm-create";
  StageProbeService service(db_path);

  naim::DesiredState state = MakeBaseState(plane);
  nlohmann::json bundle = MakeBundle(state, /*generation=*/7);
  bundle["owner_surface"] =
      nlohmann::json{{"id", 1}, {"username", "alice"}, {"role", "owner"}};

  const auto result = service.StageDelegatedPlanMeta(plane, "node-a", bundle);
  Expect(result.created && result.changed,
         "first stage reports created=true and changed=true");
  Expect(result.plane_name == plane && result.sender_node == "node-a",
         "result echoes the envelope plane name and sender node");
  Expect(result.desired_generation == 8,
         "stored generation = max(0, bundle 7) + 1 = 8");
  Expect(result.model_download.value("status", "") == "skipped",
         "no model sources in the fixture -> download report 'skipped'");

  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto stored_state = store.LoadDesiredState(plane);
  Expect(stored_state.has_value() && stored_state->plane_name == plane,
         "desired state is stored under the plane name");
  Expect(stored_state->control_root == "/naim/shared/control/" + plane,
         "stored state round-trips the renamed demo topology intact");
  Expect(store.LoadDesiredGeneration(plane).value_or(-1) == 8,
         "stored desired generation is 8");

  const auto plane_row = store.LoadPlane(plane);
  Expect(plane_row.has_value(), "the planes row is created by staging");
  Expect(plane_row->state == "stopped",
         "a staged plane is NOT started: planes.state stays 'stopped'");
  Expect(plane_row->delegated_from == "node-a",
         "the planes row is attributed delegated_from=node-a");

  const auto events = store.LoadEvents(plane);
  bool created_event_found = false;
  for (const auto& event : events) {
    if (event.event_type == "delegated-created") {
      created_event_found = true;
      const auto payload = nlohmann::json::parse(event.payload_json, nullptr, false);
      Expect(!payload.is_discarded() && payload.value("sender_node", "") == "node-a",
             "created event payload carries the sender node");
      Expect(payload.value("sender_user", "") == "alice",
             "created event payload carries the sender user (owner_surface)");
      Expect(payload.value("next_generation", -1) == 8,
             "created event payload carries the next generation");
      break;
    }
  }
  Expect(created_event_found, "event_log has a 'delegated-created' event");
}

// 2. Re-staging the SAME bundle is a pure no-op on the data: no new
//    generation, state untouched, 'delegated-staged' event with the
//    'unchanged' message. This is the idempotency contract that makes
//    reconnect replays and repeated pair beats safe (the send side re-sends
//    the bundle whenever it considers the local row stale).
void TestRestagingIdenticalBundleIsIdempotent() {
  const std::string db_path = TempDbPath("stage-idempotent");
  const std::string plane = "plane-sm-idem";
  StageProbeService service(db_path);

  naim::DesiredState state = MakeBaseState(plane);
  nlohmann::json bundle = MakeBundle(state, 7);
  (void)service.StageDelegatedPlanMeta(plane, "node-a", bundle);

  const auto result = service.StageDelegatedPlanMeta(plane, "node-a", bundle);
  Expect(!result.created && !result.changed,
         "identical re-stage reports created=false and changed=false");
  Expect(result.model_download.value("status", "") == "skipped",
         "an unchanged stage never re-enqueues model downloads");

  naim::ControllerStore store(db_path);
  store.Initialize();
  Expect(store.LoadDesiredGeneration(plane).value_or(-1) == 8,
         "generation stays frozen at 8 (no bump on identical re-stage)");

  const auto events = store.LoadEvents(plane);
  bool unchanged_event_found = false;
  for (const auto& event : events) {
    if (event.event_type == "delegated-staged" &&
        event.message == "delegated plan meta unchanged") {
      unchanged_event_found = true;
    }
  }
  Expect(unchanged_event_found,
         "identical re-stage appends a 'delegated-staged' event with the "
         "'unchanged' message (audit trail, no data change)");
}

// 3. A CHANGED bundle (real functional drift in a COMPARED section) must bump
//    the generation and rewrite the stored state. NOTE: DesiredStatesEqualForDelegation
//    compares the legacy-shaped section list (runtime/interaction/skills/knowledge
//    exist in the v2 projection; the rest — topology/apps/network/model drift —
//    is NOT currently compared on the receive side; a model or topology-only
//    re-stage is treated as unchanged. That is a known blind spot, tracked
//    separately; this test pins the compared-section contract).
void TestRestagingChangedStateBumpsGeneration() {
  const std::string db_path = TempDbPath("stage-changed");
  const std::string plane = "plane-sm-change";
  StageProbeService service(db_path);

  naim::DesiredState state = MakeBaseState(plane);
  (void)service.StageDelegatedPlanMeta(plane, "node-a", MakeBundle(state, 7));

  naim::DesiredState changed = MakeBaseState(plane);
  changed.inference.max_model_len = 16384;  // functional drift (runtime section)
  const auto result =
      service.StageDelegatedPlanMeta(plane, "node-a", MakeBundle(changed, 8));
  Expect(!result.created && result.changed,
         "changed re-stage reports created=false and changed=true");
  Expect(result.desired_generation == 9,
         "changed re-stage bumps the generation (max(8, 8) + 1 = 9)");

  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto stored_state = store.LoadDesiredState(plane);
  Expect(stored_state.has_value() &&
             stored_state->inference.max_model_len == 16384,
         "the changed runtime section is rewritten into the stored state");
  Expect(store.LoadDesiredGeneration(plane).value_or(-1) == 9,
         "stored generation follows the bump to 9");

  bool changed_event_found = false;
  for (const auto& event : store.LoadEvents(plane)) {
    if (event.event_type == "delegated-staged" &&
        event.message == "staged delegated plan meta") {
      changed_event_found = true;
    }
  }
  Expect(changed_event_found,
         "changed re-stage appends a 'delegated-staged' event with the "
         "'staged' message");
}

// 4. Delegation equality compares the plan's FUNCTIONAL sections. Drift in a
//    non-compared field (control_root) must NOT count as a change — otherwise
//    every metadata-only resync would rewrite the state and bump the
//    generation, and the idempotency contract of test 2 would be void.
void TestMetadataOnlyDriftIsNotAChange() {
  const std::string db_path = TempDbPath("stage-drift");
  const std::string plane = "plane-sm-drift";
  StageProbeService service(db_path);

  naim::DesiredState state = MakeBaseState(plane);
  (void)service.StageDelegatedPlanMeta(plane, "node-a", MakeBundle(state, 7));

  naim::DesiredState drifted = MakeBaseState(plane);
  drifted.control_root = "/naim/shared/control/elsewhere";  // metadata only
  const auto result =
      service.StageDelegatedPlanMeta(plane, "node-a", MakeBundle(drifted, 7));
  Expect(!result.created && !result.changed,
         "control_root drift alone is NOT a delegation change (section "
         "fingerprint comparison ignores non-functional fields)");
  naim::ControllerStore store(db_path);
  store.Initialize();
  Expect(store.LoadDesiredGeneration(plane).value_or(-1) == 8,
         "generation stays frozen when only metadata drifts");
}

// 5. Malformed bundles must throw (and stage nothing): an empty plane name,
//    a non-object payload, a missing desired state, and a corrupt desired
//    state JSON are all hard failures of the receive path — a half-staged
//    plane from a broken bundle would be worse than none.
void TestMalformedBundlesThrowAndStageNothing() {
  const std::string db_path = TempDbPath("stage-malformed");
  StageProbeService service(db_path);
  const std::string plane = "plane-sm-bad";

  ExpectThrows([&] { service.StageDelegatedPlanMeta("", "node-a", MakeBundle(MakeBaseState(plane), 1)); },
               "plane_name is empty");

  ExpectThrows([&] { service.StageDelegatedPlanMeta(plane, "node-a", nlohmann::json::array()); },
               "bundle payload must be an object");

  ExpectThrows([&] { service.StageDelegatedPlanMeta(plane, "node-a", nlohmann::json::object()); },
               "desired_state_v2 is empty");

  nlohmann::json corrupt = nlohmann::json::object();
  corrupt["desired_state_v2"] = "{ this is not valid json";
  ExpectThrows([&] { service.StageDelegatedPlanMeta(plane, "node-a", corrupt); },
               "invalid desired_state_v2");

  naim::ControllerStore store(db_path);
  store.Initialize();
  Expect(!store.LoadDesiredState(plane).has_value(),
         "no desired state survives a malformed bundle");
  Expect(!store.LoadPlane(plane).has_value(),
         "no planes row survives a malformed bundle");
  Expect(store.LoadEvents(plane).empty(), "no events are appended for a malformed bundle");
}

// 6. The envelope plane name and the state's own plane name must agree — a
//    mismatch means the pair sent the wrong bundle (or a corrupted one) and
//    staging it would silently overwrite a different plane.
void TestEnvelopeNameMismatchThrows() {
  const std::string db_path = TempDbPath("stage-mismatch");
  StageProbeService service(db_path);
  naim::DesiredState state = MakeBaseState("some-other-plane");
  ExpectThrows([&] {
    service.StageDelegatedPlanMeta("plane-sm-mismatch", "node-a", MakeBundle(state, 1));
  }, "envelope plane_name mismatch");
}

}  // namespace

int controller_delegation_stage_meta_tests() {
  TestStageCreatesPlaneAndAttributesSender();
  TestRestagingIdenticalBundleIsIdempotent();
  TestRestagingChangedStateBumpsGeneration();
  TestMetadataOnlyDriftIsNotAChange();
  TestMalformedBundlesThrowAndStageNothing();
  TestEnvelopeNameMismatchThrows();
  std::printf("delegation StageDelegatedPlanMeta (staging + idempotency): OK\n");
  return 0;
}


