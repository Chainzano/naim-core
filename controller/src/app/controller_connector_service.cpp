#include "app/controller_connector_service.h"
#include "http/controller_http_transport.h"

#include <iostream>
#include <naim/state/interaction_direct_proxy_secret.h>
#include <naim/state/sqlite_store.h>
#include <naim/state/state_json_runtime_codecs.h>
#include <nlohmann/json.hpp>
#include "infra/controller_network_manager.h"
#include "interaction/interaction_request_contract_support.h"
#include "interaction/interaction_sse_frame_builder.h"
#include "knowledge/knowledge_vault_service_repository.h"
#include "model/model_library_service.h"
#include "model/model_library_support.h"
#include "infra/controller_request_support.h"
#include "app/controller_plane_component_factory.h"
#include <filesystem>
#include "naim/state/state_json.h"
#include "telemetry/telemetry_live_store.h"
#include <app/controller_connector_session.h>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/strand.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <assert.h>


namespace naim::controller {

namespace {

// Overload thresholds for isOverload().
//
// IMPORTANT: kOverloadEnterThreshold MUST match the proxy's pairing threshold in
// naim-server-connector (connector.cpp UpdateNode/RecalculatePairs pair a node
// when its reported load is > 0.5). If the controller only delegated at a HIGHER
// threshold than the proxy pairs at, a node whose load sits in between would be
// paired by the proxy (becoming Ready) yet never delegate — the "pair forms but
// create-plan does not delegate" field failure. Enter at 0.5 (aligned with the
// proxy), with a small hysteresis band (exit 0.4) to avoid flapping.
constexpr double kOverloadEnterThreshold = 0.5;
constexpr double kOverloadExitThreshold = 0.4;

bool IsTerminalProxyPhase(const std::string &phase) {
  return phase == "running" || phase == "failed";
}

bool ProxyStatusIsTerminal(const nlohmann::json &status) {
  return IsTerminalProxyPhase(status.value("phase", ""));
}

int GetEnvIntOr(const char* name, int fallback) {
  const char* value = std::getenv(name);
  if (value == nullptr || *value == '\0') {
    return fallback;
  }
  return std::stoi(value);
}

// Test seam: NAIM_LOAD_OVERRIDE=<0..1> forces the node's effective load for
// BOTH the overload classification (isOverload) and the load reported to the
// connector proxy, bypassing real telemetry entirely. This lets the
// delegation integration test pin node A as overloaded and node B as free
// regardless of the real GPU/CPU state (e.g. a busy GPU would otherwise make
// the "free" node look overloaded to the proxy). Never set in production, so
// it cannot affect real behavior. Returns std::nullopt when the variable is
// absent or not a valid number.
std::optional<float> LoadOverrideFromEnv() {
  const char* value = std::getenv("NAIM_LOAD_OVERRIDE");
  if (value == nullptr || *value == '\0') {
    return std::nullopt;
  }
  char* end = nullptr;
  const float parsed = std::strtof(value, &end);
  if (end == nullptr || end == value) {
    return std::nullopt;  // not a number
  }
  float clamped = parsed;
  if (clamped < 0.0f) {
    clamped = 0.0f;
  }
  if (clamped > 1.0f) {
    clamped = 1.0f;
  }
  return clamped;
}

}  // namespace

ControllerConnectorService::ControllerConnectorService(
  const std::string &db_path,
  const std::string &connector_host,
  const std::string &node_name,
  int connector_port,
  int connector_proxy_port) {

  db_path_ = db_path;
  node_name_ = node_name;
  host_ = connector_host;
  port_ = connector_port;
  proxy_port_ = connector_proxy_port;

  if (auto host_name = std::getenv("NAIM_HOSTD_NODE_NAME")) {
    node_name_ = host_name;
  }

  if (node_name_.empty()) {
    throw std::runtime_error("The ControllerConnectorService required node_name");
  }

  status_ = NotAvailable;
  try {
    resolvePing();
  } catch (...) {
    // Tests / offline staging construct the service without a live
    // connector: keep NotAvailable instead of throwing from the ctor.
    status_ = NotAvailable;
  }
}

ControllerConnectorService::~ControllerConnectorService() {
  running_ = false;

  if (refreshing_thread_.joinable())
    refreshing_thread_.join();
}

ControllerConnectorService::Status ControllerConnectorService::status() const {
  return status_.load();
}

void ControllerConnectorService::setStatus(Status newStatus) {
  status_ = newStatus;
}

void ControllerConnectorService::run() {
  // running_ = true;
  _currentContext = std::make_shared<boost::asio::io_context>();//boost::asio::io_context io_context;

  tcp::resolver resolver(*_currentContext);
  // Cache the resolved proxy endpoints so Reconnect() can re-establish the
  // session without a blocking resolve on the io thread.
  proxy_endpoints_ = resolver.resolve(host_, std::to_string(proxy_port_));

  // Create persistent async proxy session
  auto session = std::make_shared<ProxyAsyncSession>(
    tcp::socket(*_currentContext),
    std::bind(&ControllerConnectorService::HandleMessage, this,
              std::placeholders::_1, std::placeholders::_2),
    std::bind(&ControllerConnectorService::HandleError, this,
              std::placeholders::_1, std::placeholders::_2));

  _currentSession.store(session);
  session->Start(proxy_endpoints_);

  refreshing_thread_ = std::thread(std::bind(&ControllerConnectorService::SendNodeStatusLoop, this));

  _currentContext->restart(); // not blocking fetch connections and packages - next we will call pull function.
}

void ControllerConnectorService::pull() {
  if (_currentContext)
    _currentContext->poll();
}

namespace {

// Sanitize an in-memory copy of the sender DesiredState for delegation.
// Existing v1/v2 codecs are only called, never modified; DB content is untouched.
// Models themselves are NOT packed (too heavy) - only micro deploy instructions
// (model_id + source urls + sha/target/quantization) stay in the payload.
std::string SlugSegment(const std::string &value) {
  std::string out;
  out.reserve(value.size());
  for (char ch : value) {
    const unsigned char uch = static_cast<unsigned char>(ch);
    if ((uch >= 'a' && uch <= 'z') || (uch >= 'A' && uch <= 'Z') ||
        (uch >= '0' && uch <= '9') || ch == '.' || ch == '-' || ch == '_') {
      out.push_back(ch);
    } else if (ch == '/' || ch == '\\' || ch == ' ' || ch == '?' || ch == '&' || ch == '=') {
      out.push_back('_');
    }
  }
  while (!out.empty() && (out.front() == '_' || out.front() == '.')) {
    out.erase(out.begin());
  }
  while (!out.empty() && (out.back() == '_' || out.back() == '.')) {
    out.pop_back();
  }
  if (out.empty()) {
    return "asset";
  }
  return out;
}
naim::DesiredState SanitizeDelegatedDesiredState(const naim::DesiredState &source) {
  naim::DesiredState state = source;
  naim::RemoveInteractionDirectProxyToken(&state);
  if (state.app_host.has_value()) {
    // Keep only the address; ssh key path / username / password never leave sender.
    naim::ExternalAppHostConfig host;
    host.address = state.app_host->address;
    state.app_host = host;
  }
  if (state.bootstrap_model.has_value()) {
    naim::BootstrapModelSpec bootstrap;
    bootstrap.model_id = state.bootstrap_model->model_id;
    bootstrap.served_model_name = state.bootstrap_model->served_model_name;
    bootstrap.materialization_mode = state.bootstrap_model->materialization_mode;
    bootstrap.source_format = state.bootstrap_model->source_format;
    bootstrap.source_quantization = state.bootstrap_model->source_quantization;
    bootstrap.desired_output_format = state.bootstrap_model->desired_output_format;
    bootstrap.quantization = state.bootstrap_model->quantization;
    bootstrap.source_url = state.bootstrap_model->source_url;
    bootstrap.source_urls = state.bootstrap_model->source_urls;
    bootstrap.target_filename = state.bootstrap_model->target_filename;
    bootstrap.sha256 = state.bootstrap_model->sha256;
    // local_path / source_node_name / source_paths / host paths stay on sender.
    state.bootstrap_model = bootstrap;
  }
  for (auto &instance : state.instances) {
    // Sender-local absolute host paths must not leak; receiver rematerializes.
    for (auto &mount : instance.app_model_mounts) {
      mount.source_node_name.clear();
      mount.source_paths.clear();
      mount.host_path.clear();
    }
  }
  if (state.voice_listener.has_value()) {
    state.voice_listener->model.source_node_name.clear();
    state.voice_listener->model.source_paths.clear();
    state.voice_listener->model.host_path.clear();
  }
  if (state.voice_maker.has_value()) {
    state.voice_maker->model.source_node_name.clear();
    state.voice_maker->model.source_paths.clear();
    state.voice_maker->model.host_path.clear();
  }
  return state;
}

std::string DelegatedKnowledgeServiceId(const std::string &orig_service_id,
                                        const std::string &sender_node,
                                        const std::string &plane_name) {
  const std::string orig = SlugSegment(orig_service_id.empty() ? "kv" : orig_service_id);
  return orig + "_from_" + SlugSegment(sender_node.empty() ? "unknown" : sender_node) + "_" +
         SlugSegment(plane_name.empty() ? "plane" : plane_name);
}

std::string DesiredSectionFingerprint(const nlohmann::json &value) {
  return value.is_discarded() ? std::string{} : value.dump();
}

bool DesiredStatesEqualForDelegation(const naim::DesiredState &current,
                                     const naim::DesiredState &incoming) {
  const std::string current_json = naim::SerializeDesiredStateV2Json(current);
  const std::string incoming_json = naim::SerializeDesiredStateV2Json(incoming);
  if (current_json == incoming_json) {
    return true;
  }
  const nlohmann::json current_value =
      nlohmann::json::parse(current_json, nullptr, false);
  const nlohmann::json incoming_value =
      nlohmann::json::parse(incoming_json, nullptr, false);
  if (current_value.is_discarded() || incoming_value.is_discarded()) {
    return false;
  }
  static const char *kSections[] = {"inference", "worker_group", "gateway",
                                    "runtime",   "interaction",  "skills",
                                    "browsing",  "knowledge",    "voice",
                                    "turboquant", "instances",    "disks",
                                    "nodes",     "bootstrap_model"};
  for (const char *section : kSections) {
    const nlohmann::json current_section =
        current_value.contains(section) ? current_value.at(section) : nlohmann::json();
    const nlohmann::json incoming_section = incoming_value.contains(section)
                                                ? incoming_value.at(section)
                                                : nlohmann::json();
    if (DesiredSectionFingerprint(current_section) !=
        DesiredSectionFingerprint(incoming_section)) {
      return false;
    }
  }
  return true;
}

std::string DelegatedStorageRoot(naim::ControllerStore &store,
                                 const std::string &node_name) {
  if (!node_name.empty()) {
    if (const auto host = store.LoadRegisteredHost(node_name)) {
      const auto caps = nlohmann::json::parse(host->capabilities_json, nullptr, false);
      if (caps.is_object() && caps.contains("storage_root") &&
          caps.at("storage_root").is_string()) {
        const std::string root = caps.at("storage_root").get<std::string>();
        if (!root.empty() && root.front() == '/') {
          return root;
        }
      }
    }
  }
  if (const char *env_value = std::getenv("NAIM_NODE_MODEL_LIBRARY_ROOTS")) {
    std::string current;
    for (const char *p = env_value;; ++p) {
      if (*p == ':' || *p == ';' || *p == '\0') {
        std::string v = current;
        const auto first = v.find_first_not_of(" \t");
        const auto last = v.find_last_not_of(" \t");
        v = (first == std::string::npos) ? "" : v.substr(first, last - first + 1);
        if (!v.empty() && v.front() == '/') {
          return v;
        }
        current.clear();
        if (*p == '\0') {
          break;
        }
      } else {
        current.push_back(*p);
      }
    }
  }
  return "/naim/shared/models";
}

struct DelegatedModelSource {
  std::string label;
  std::string model_id;
  std::vector<std::string> urls;
};

std::vector<DelegatedModelSource> CollectDelegatedModelSources(
    const naim::DesiredState &incoming) {
  std::vector<DelegatedModelSource> sources;
  auto push_urls = [&](std::string label, std::string model_id,
                       std::vector<std::string> urls,
                       const std::optional<std::string> &single) {
    if (single.has_value() && !single->empty()) {
      urls.insert(urls.begin(), *single);
    }
    std::vector<std::string> cleaned;
    for (auto &url : urls) {
      if (!url.empty()) {
        cleaned.push_back(std::move(url));
      }
    }
    if (cleaned.empty()) {
      return;
    }
    DelegatedModelSource source;
    source.label = std::move(label);
    source.model_id = std::move(model_id);
    source.urls = std::move(cleaned);
    sources.push_back(std::move(source));
  };
  if (incoming.bootstrap_model.has_value()) {
    push_urls("bootstrap", incoming.bootstrap_model->model_id,
              incoming.bootstrap_model->source_urls, incoming.bootstrap_model->source_url);
  }
  for (const auto &instance : incoming.instances) {
    for (const auto &mount : instance.app_model_mounts) {
      // NOTE: callers must pass the RAW desired state here — the delegation
      // sanitizer clears mount source_paths, so collecting after sanitize
      // would silently drop every mount model. AppModelMountSpec carries
      // source_path (single) + source_paths (list), no source_url.
      std::vector<std::string> mount_urls = mount.source_paths;
      if (!mount.source_path.empty()) {
        mount_urls.insert(mount_urls.begin(), mount.source_path);
      }
      push_urls("mount:" + mount.name, mount.name, mount_urls, std::nullopt);
    }
  }
  if (incoming.voice_listener.has_value()) {
    const auto &model = incoming.voice_listener->model;
    std::vector<std::string> voice_urls = model.source_paths;
    if (!model.source_path.empty()) {
      voice_urls.insert(voice_urls.begin(), model.source_path);
    }
    push_urls("voice-listener:" + model.name, model.name, voice_urls, std::nullopt);
  }
  if (incoming.voice_maker.has_value()) {
    const auto &model = incoming.voice_maker->model;
    std::vector<std::string> voice_urls = model.source_paths;
    if (!model.source_path.empty()) {
      voice_urls.insert(voice_urls.begin(), model.source_path);
    }
    push_urls("voice-maker:" + model.name, model.name, voice_urls, std::nullopt);
  }
  std::vector<DelegatedModelSource> deduped;
  for (auto &source : sources) {
    bool seen = false;
    for (const auto &kept : deduped) {
      if (kept.urls == source.urls) {
        seen = true;
        break;
      }
    }
    if (!seen) {
      deduped.push_back(std::move(source));
    }
  }
  return deduped;
}

bool DelegatedDownloadAlreadyQueued(naim::ControllerStore &store,
                                    const std::string &target_root,
                                    const std::string &model_id) {
  for (const auto &job : store.LoadModelLibraryDownloadJobs()) {
    if (job.hidden || job.target_root != target_root) {
      continue;
    }
    if (!model_id.empty() && job.model_id != model_id) {
      continue;
    }
    if (job.status == "queued" || job.status == "running" ||
        job.status == "completed") {
      return true;
    }
  }
  return false;
}

std::string DelegatedPlaneRoot(const std::string &storage_root,
                                const std::string &sender_node,
                                const std::string &plane_name) {
  return storage_root + "/delegated/" +
         SlugSegment(sender_node.empty() ? "unknown" : sender_node) + "/" +
         SlugSegment(plane_name.empty() ? "plane" : plane_name);
}

bool DelegatedRootMatchesPlane(const std::string &target_root,
                               const std::string & /*storage_root*/,
                               const std::string &sender_node,
                               const std::string &plane_name) {
  if (target_root.find("/delegated/") == std::string::npos) {
    return false;
  }
  if (sender_node.empty() && plane_name.empty()) {
    return true;
  }
  const std::string root_hint =
      "/delegated/" + SlugSegment(sender_node.empty() ? "unknown" : sender_node);
  if (target_root.find(root_hint) == std::string::npos) {
    return false;
  }
  if (plane_name.empty()) {
    return true;
  }
  const std::string full_hint = root_hint + "/" + SlugSegment(plane_name);
  if (target_root.find(full_hint) != std::string::npos) {
    return true;
  }
  // Raw (pre-slug) fallback for jobs queued before slugging was unified.
  return target_root.find("/" + plane_name) != std::string::npos ||
         (target_root.size() >= plane_name.size() &&
          target_root.compare(target_root.size() - plane_name.size(), plane_name.size(),
                              plane_name) == 0);
}

nlohmann::json EnqueueSingleDelegatedDownload(
    const std::string &db_path, const DelegatedModelSource &source,
    const std::string &target_root) {
  nlohmann::json item = nlohmann::json::object();
  item["label"] = source.label;
  item["model_id"] = source.model_id;
  item["target_root"] = target_root;
  HttpRequest request;
  request.method = "POST";
  request.path = "/api/v1/model-library/downloads";
  request.headers["Content-Type"] = "application/json";
  nlohmann::json body = nlohmann::json::object();
  body["model_id"] = source.model_id;
  body["source_urls"] = source.urls;
  body["target_root"] = target_root;
  body["target_subdir"] = "";
  body["format"] = "source";
  request.body = body.dump();
  const naim::controller::ControllerRequestSupport request_support;
  const ModelLibraryService model_library{ModelLibrarySupport(request_support)};
  const HttpResponse response = model_library.EnqueueDownload(db_path, request);
  nlohmann::json response_body = nlohmann::json::object();
  try {
    const auto parsed = nlohmann::json::parse(response.body, nullptr, false);
    if (!parsed.is_discarded()) {
      response_body = parsed;
    }
  } catch (...) {
  }
  item["status"] = response.status_code == 202 ? "accepted" : "failed";
  item["http_status"] = response.status_code;
  item["response"] = response_body;
  return item;
}

nlohmann::json EnqueueDelegatedModelDownload(
    const std::string &db_path, const naim::DesiredState &incoming,
    const std::string &plane_name, const std::string &storage_root,
    const std::string &sender_node, const std::string & /*sender_user*/) {
  nlohmann::json report = nlohmann::json::object();
  const auto sources = CollectDelegatedModelSources(incoming);
  if (sources.empty()) {
    report["status"] = "skipped";
    report["reason"] = "no model sources";
    report["downloads"] = nlohmann::json::array();
    return report;
  }
  // Single unified root: delegated/<slug(sender)>/<slug(plane)>.
  // sender_user is display-only (event payload) so delete/status filters
  // always resolve the same directory that enqueue wrote.
  const std::string target_root = DelegatedPlaneRoot(storage_root, sender_node, plane_name);
  naim::ControllerStore store(db_path);
  store.Initialize();
  nlohmann::json downloads = nlohmann::json::array();
  for (const auto &source : sources) {
    if (DelegatedDownloadAlreadyQueued(store, target_root, source.model_id)) {
      nlohmann::json item = nlohmann::json::object();
      item["label"] = source.label;
      item["model_id"] = source.model_id;
      item["target_root"] = target_root;
      item["status"] = "already_queued";
      downloads.push_back(std::move(item));
      continue;
    }
    downloads.push_back(EnqueueSingleDelegatedDownload(db_path, source, target_root));
  }
  report["target_root"] = target_root;
  report["downloads"] = std::move(downloads);
  bool any_failed = false;
  for (const auto &item : report.at("downloads")) {
    if (item.value("status", "") == "failed") {
      any_failed = true;
      break;
    }
  }
  report["status"] = any_failed ? "partial" : "accepted";
  return report;
}
}  // namespace

nlohmann::json ControllerConnectorService::resolvePlanMetaData(
    const std::string &plane_name, ControllerStore &store) {
  // Read-only export built only from existing Load* accessors.
  const auto plane = store.LoadPlane(plane_name);
  if (!plane.has_value()) {
    throw std::runtime_error("resolvePlanMetaData: unknown plane '" + plane_name + "'");
  }
  const auto desired = store.LoadDesiredState(plane_name);
  if (!desired.has_value()) {
    throw std::runtime_error("resolvePlanMetaData: no desired state for plane '" + plane_name + "'");
  }
  const int generation = store.LoadDesiredGeneration(plane_name).value_or(0);

  naim::PlaneMigrationBundle bundle;
  bundle.plane = *plane;
  bundle.skills = store.LoadPlaneSkills(plane_name);
  bundle.skill_bindings = store.LoadPlaneSkillBindings(plane_name, std::nullopt);
  bundle.desired_generation = generation;
  bundle.desired_state_v2_json =
      naim::SerializeDesiredStateV2Json(SanitizeDelegatedDesiredState(*desired));

  if (const auto owner = store.LoadPlaneOwnerUser(plane_name); owner.has_value()) {
    // Surface identity only: id/username/role, no password_hash or tokens.
    naim::PlaneDelegatedOwnerSurface surface;
    surface.id = owner->id;
    surface.username = owner->username;
    surface.role = owner->role;
    bundle.owner_surface = surface;
  }

  if (desired->knowledge.has_value()) {
    KnowledgeVaultServiceRepository vault_repo;
    if (const auto vault = vault_repo.LoadService(db_path_, desired->knowledge->service_id);
        vault.has_value()) {
      naim::PlaneKnowledgeRef ref;
      ref.service_id = vault->service_id;
      ref.schema_version = vault->schema_version;
      ref.index_epoch = vault->index_epoch;
      ref.lineage_id = vault->lineage_id;
      ref.head_event_hash = vault->head_event_hash;
      ref.latest_event_sequence = vault->latest_event_sequence;
      bundle.knowledge_refs.push_back(std::move(ref));
    }
  }

  return nlohmann::json::parse(naim::SerializePlaneMigrationBundleJson(bundle));
}

void ControllerConnectorService::SendPlanMetaOnce(const std::string &plane_name,
                                                 ControllerStore &store) {
  const auto plane = store.LoadPlane(plane_name);
  if (!plane.has_value()) {
    throw std::runtime_error("SendPlanMeta: unknown plane '" + plane_name + "'");
  }
  if (!plane->delegated_on.empty()) {
    return;
  }
  if (!CurrentSession()) {
    throw std::runtime_error("SendPlanMeta: proxy session is not connected");
  }
  // First delegation: send minimal meta once, then mark local row as delegated.
  // Re-send happens only after local reconfiguration (delegated_on reset).
  const auto plan_meta = resolvePlanMetaData(plane_name, store);
  const std::string sender_node =
      node_name_.empty() ? std::string("unknown") : node_name_;
  nlohmann::json meta_envelope = nlohmann::json::object();
  meta_envelope["type"] = "start_plan_meta";
  meta_envelope["plane_name"] = plane_name;
  // Attribution for the pair: the receiving node stores this as delegated_from.
  meta_envelope["sender_node"] = sender_node;
  meta_envelope["payload"] = plan_meta;
  CurrentSession()->PlanToWrite(meta_envelope);
  store.UpdatePlaneDelegatedOn(plane_name, sender_node);
}

void ControllerConnectorService::StartPlanImpl(const std::string &plane_name) {
  if (status() != Ready) {
    throw std::runtime_error("StartPlan: connector pair is not ready");
  }

  naim::ControllerStore store(db_path_);
  store.Initialize();

  const auto plane = store.LoadPlane(plane_name);
  if (!plane.has_value()) {
    throw std::runtime_error("StartPlan: unknown plane '" + plane_name + "'");
  }

  if (!CurrentSession()) {
    throw std::runtime_error("StartPlan: proxy session is not connected");
  }

  SendPlanMetaOnce(plane_name, store);

  nlohmann::json request = nlohmann::json::object();
  request["type"] = "start_plan";
  request["plane_name"] = plane_name;
  CurrentSession()->PlanToWrite(request);
  // Wait for the helper node's terminal proxy phase (running/failed);
  // a timeout leaves the plan in deploying — the status loop keeps reporting.
  const nlohmann::json answer = WaitProxyPlanStatus(plane_name, std::chrono::seconds(120));
  const std::string phase = answer.value("phase", "");
  if (phase == "failed") {
    throw std::runtime_error("StartPlan: pair node failed to deploy plan '" + plane_name +
                             "': " + answer.value("error", "unknown error"));
  }
}

void ControllerConnectorService::StopPlanImpl(const std::string& plane_name) {
  if (plane_name.empty()) {
    return;
  }
  if (CurrentSession()) {
    nlohmann::json request = nlohmann::json::object();
    request["type"] = "stop_plan";
    request["plane_name"] = plane_name;
    CurrentSession()->PlanToWrite(request);
  }

  WaitProxyPlanStatus(plane_name, std::chrono::seconds(15));
}

void ControllerConnectorService::DeleteDelegatedPlanImpl(const std::string& plane_name) {
  if (plane_name.empty()) {
    return;
  }
  if (CurrentSession()) {
    nlohmann::json request = nlohmann::json::object();
    request["type"] = "delete_plan";
    request["plane_name"] = plane_name;
    CurrentSession()->PlanToWrite(request);
  }
  (void)WaitProxyPlanStatus(plane_name, std::chrono::seconds(15));
}

void ControllerConnectorService::CreatePlanImpl(const std::string &plane_name) {
  if (status() != Ready) {
    throw std::runtime_error("CreatePlan: connector pair is not ready");
  }

  naim::ControllerStore store(db_path_);
  store.Initialize();

  const auto plane = store.LoadPlane(plane_name);
  if (!plane.has_value()) {
    throw std::runtime_error("CreatePlan: unknown plane '" + plane_name + "'");
  }

  if (!CurrentSession()) {
    throw std::runtime_error("CreatePlan: proxy session is not connected");
  }

  // Create-only: reuse the staging side (start_plan_meta) without sending
  // start_plan. The pair node creates/stages the plan (desired state, skills,
  // model downloads) but never starts it.
  SendPlanMetaOnce(plane_name, store);
  // Wait for the staged ack (a "staged" field / deploying phase) — NOT for the
  // terminal running phase. A timeout leaves the plan in deploying — the status
  // loop keeps reporting, models may still download.
  const nlohmann::json answer =
      WaitProxyPlanStatusStaged(plane_name, std::chrono::seconds(30));
  const std::string phase = answer.value("phase", "");
  if (phase == "failed") {
    throw std::runtime_error("CreatePlan: pair node failed to stage plan '" + plane_name +
                             "': " + answer.value("error", "unknown error"));
  }
}

ControllerConnectorService::DelegatedLifecycleResult
ControllerConnectorService::CreateDelegatedPlan(const std::string &plane_name) {
  DelegatedLifecycleResult result;
  // Create-only send side (meta once + staged-ack wait, no start_plan) and
  // shapes the answer like an upsert response:
  // {status, action: create-plane, plane_name, delegated}.
  // Throws on failed phase so the caller can fall back to local creation.
  CreatePlanImpl(plane_name);
  const nlohmann::json status = GetProxyPlanStatus(plane_name);
  const nlohmann::json staged = status.value("staged", nlohmann::json::object());
  result.http_code = 200;
  result.payload = nlohmann::json{{"status", "ok"},
                                  {"action", "create-plane"},
                                  {"exit_code", 0},
                                  {"plane_name", plane_name},
                                  {"delegated", true},
                                  {"phase", status.value("phase", "deploying")},
                                  {"created", staged.value("created", false)},
                                  {"changed", staged.value("changed", false)},
                                  {"output", "plan staged on pair node, phase: " +
                                                 status.value("phase", "deploying")}};
  return result;
}

ControllerConnectorService::DelegatedLifecycleResult
ControllerConnectorService::StartDelegatedPlanStart(const std::string &plane_name) {
  DelegatedLifecycleResult result;
  // Runs the full send side (meta once + start_plan + terminal-phase wait)
  // and shapes the answer like PlaneHttpService::HandlePlanePath /start:
  // {status, action: start-plane, plane_name, delegated, phase}.
  // Throws on failed phase so the interceptor can fall back to local start.
  StartPlanImpl(plane_name);
  const nlohmann::json status = GetProxyPlanStatus(plane_name);
  const std::string phase = status.value("phase", "deploying");
  result.http_code = 200;
  result.payload = nlohmann::json{{"status", "ok"},
                                  {"action", "start-plane"},
                                  {"exit_code", 0},
                                  {"plane_name", plane_name},
                                  {"delegated", true},
                                  {"phase", phase},
                                  {"output", "plan delegated to pair node, phase: " + phase}};
  return result;
}

ControllerConnectorService::DelegatedLifecycleResult
ControllerConnectorService::StopDelegatedPlane(const std::string &plane_name) {
  DelegatedLifecycleResult result;
  StopPlanImpl(plane_name);
  const nlohmann::json status = GetProxyPlanStatus(plane_name);
  result.http_code = 200;
  result.payload = nlohmann::json{{"status", "ok"},
                                  {"action", "stop-plane"},
                                  {"exit_code", 0},
                                  {"plane_name", plane_name},
                                  {"delegated", true},
                                  {"phase", status.value("phase", "deploying")},
                                  {"output", "delegated plan stop requested on pair node"}};
  return result;
}

ControllerConnectorService::DelegatedLifecycleResult
ControllerConnectorService::DeleteDelegatedPlane(const std::string &plane_name) {
  DelegatedLifecycleResult result;
  DeleteDelegatedPlanImpl(plane_name);
  result.http_code = 200;
  result.payload = nlohmann::json{{"status", "ok"},
                                  {"action", "delete-plane"},
                                  {"exit_code", 0},
                                  {"plane_name", plane_name},
                                  {"delegated", true},
                                  {"output", "delegated plan delete requested on pair node"}};
  return result;
}

nlohmann::json ControllerConnectorService::GetProxyPlanStatus(
    const std::string &plane_name) const {
  std::lock_guard<std::mutex> lock(proxy_status_mutex_);
  const auto it = last_proxy_status_.find(plane_name);
  if (it == last_proxy_status_.end()) {
    return nlohmann::json::object();
  }
  return it->second;
}

nlohmann::json ControllerConnectorService::WaitProxyPlanStatus(
    const std::string &plane_name, std::chrono::milliseconds timeout) const {
  std::unique_lock<std::mutex> lock(proxy_status_mutex_);
  proxy_status_cv_.wait_for(lock, timeout, [&] {
    const auto it = last_proxy_status_.find(plane_name);
    return it != last_proxy_status_.end() &&
           ProxyStatusIsTerminal(it->second);
  });
  const auto it = last_proxy_status_.find(plane_name);
  if (it == last_proxy_status_.end()) {
    return nlohmann::json::object();
  }
  return it->second;
}

nlohmann::json ControllerConnectorService::WaitProxyPlanStatusStaged(
    const std::string &plane_name, std::chrono::milliseconds timeout) const {
  std::unique_lock<std::mutex> lock(proxy_status_mutex_);
  proxy_status_cv_.wait_for(lock, timeout, [&] {
    const auto it = last_proxy_status_.find(plane_name);
    if (it == last_proxy_status_.end()) {
      return false;
    }
    // Satisfied by a staged ack (has a "staged" field) or a terminal phase.
    return it->second.contains("staged") || ProxyStatusIsTerminal(it->second);
  });
  const auto it = last_proxy_status_.find(plane_name);
  if (it == last_proxy_status_.end()) {
    return nlohmann::json::object();
  }
  return it->second;
}

void ControllerConnectorService::RememberProxyPlanStatus(const std::string &plane_name,
                                                         const nlohmann::json &status) {
  {
    std::lock_guard<std::mutex> lock(proxy_status_mutex_);
    last_proxy_status_[plane_name] = status;
  }
  proxy_status_cv_.notify_all();
}

void ControllerConnectorService::DelegatedPlanesList() {
  // probably ot required.
}

bool ControllerConnectorService::isOverload() const {

  // Test seam: an explicit load override (NAIM_LOAD_OVERRIDE) bypasses telemetry
  // entirely so tests can pin a node as overloaded/free regardless of real
  // hardware state. Uses the same enter/exit hysteresis as the telemetry path.
  if (const std::optional<float> override_load = LoadOverrideFromEnv()) {
    const float load = *override_load;
    if (overloaded_) {
      if (load < kOverloadExitThreshold) {
        overloaded_ = false;
      }
    } else if (load >= kOverloadEnterThreshold) {
      overloaded_ = true;
    }
    return overloaded_;
  }

  // forse mark node as overrload
  if (GetEnvIntOr("NAIM_OVERLOAD", 0)) {
    return true;
  }

  naim::HostTotalTelemetryFrame state =
    naim::controller::TelemetryLiveStore::Instance().BuildTotalWorkload();

  const double load = std::max(state.cpu, state.gpu);
  if (overloaded_) {
    if (load < kOverloadExitThreshold) {
      overloaded_ = false;
    }
  } else if (load >= kOverloadEnterThreshold) {
    overloaded_ = true;
  }
  return overloaded_;
}

void ControllerConnectorService::resolvePing() {
  naim::controller::ControllerEndpointTarget connector_targt;
  connector_targt.host = host_;
  connector_targt.port = port_;
  connector_targt.raw = host_ + ":" + std::to_string(port_);

  setStatus(NotAvailable);
  try {
    auto responce = SendControllerHttpRequest(connector_targt, "GET", "ping", {});
    if (responce.status_code == 200) {
      setStatus(Available);
    }
  } catch (...) {
    // Connector unreachable (down / not started yet): stay NotAvailable.
    // The status loop (and the ctor path) retries on the next tick instead
    // of letting the exception escape — an uncaught throw here would
    // terminate the whole controller process.
  }
}

void ControllerConnectorService::HandleMessage(const nlohmann::json &message, std::weak_ptr<Session> sender) {
  std::string type = message.value("type", "");

  if (type.empty()) {
    throw std::runtime_error("Handle wrong package type. The type can't be empty");
  }

  if (_currentSession.load() != sender.lock()) {
    throw std::runtime_error("Sender is not matched with connection sender");
  }

  // Any message from the current session proves the WS is alive; clear the
  // "disconnected" flag set by HandleError so the status loop can send beats.
  connected_ = true;

  if (type == "proxystatus") {
    bool hasPair = message.value("has_pair", false);
    if (hasPair) {
      setStatus(Ready);
    } else {
      setStatus(Available);
    }

    return;
  }


  // redirected packages form pair node (client size)
  if (type == "plan_status") {
    // Proxy statuses from the helping pair (transfer/deploy progress).
    const auto payload = message.value("payload", nlohmann::json::object());
    const std::string plane_name =
        payload.value("plane_name", message.value("plane_name", ""));
    if (!plane_name.empty()) {
      RememberProxyPlanStatus(plane_name, payload);
    }
    std::cerr << "plan_status plane=" << plane_name << " payload=" << payload.dump()
              << std::endl;
    return;
  }

  // redirected packages from pair (server side)
  if (type == "start_plan") {
    // Remote start on the helper node (decision 2): never an error while
    // models are still transferring — answer with the current proxy status.
    // On failure only report (decision 1), the user resubmits a fixed plan.
    // When transfer is done, run the standard local start path.
    const auto payload = message.value("payload", nlohmann::json::object());

    const std::string plane_name =
        payload.value("plane_name", message.value("plane_name", ""));
    const std::string sender_node =
        payload.value("sender_node", message.value("sender_node", ""));

    if (plane_name.empty()) {
      nlohmann::json status = nlohmann::json::object();
      status["status"] = "error";
      status["error"] = "start_plan: plane_name is empty";
      SendPlanStatus(plane_name, sender_node, status);
      return;
    }
    const nlohmann::json proxy_status = BuildProxyPlanStatus(plane_name, sender_node);
    const std::string phase = proxy_status.value("phase", "deploying");
    if (phase == "failed" || phase == "transferring") {
      SendPlanStatus(plane_name, sender_node, proxy_status);
      return;
    }

    try {
      const auto plane_service =
          naim::controller::ControllerPlaneComponentFactory().CreatePlaneService(db_path_);
      const int rc = plane_service.StartPlane(plane_name);
      nlohmann::json status = BuildProxyPlanStatus(plane_name, sender_node);
      status["start_rc"] = rc;
      SendPlanStatus(plane_name, sender_node, status);
    } catch (const std::exception &error) {
      nlohmann::json status = BuildProxyPlanStatus(plane_name, sender_node);
      status["phase"] = "failed";
      status["error"] = error.what();
      SendPlanStatus(plane_name, sender_node, status);
    }
    return;
  }

  // redirected packages from pair (server side)
  if (type == "stop_plan" || type == "delete_plan") {
    const auto payload = message.value("payload", nlohmann::json::object());
    const std::string plane_name =
        payload.value("plane_name", message.value("plane_name", ""));
    if (plane_name.empty()) {
      nlohmann::json status = nlohmann::json::object();
      status["status"] = "error";
      status["error"] = std::string(type) + ": plane_name is empty";
      SendPlanStatus(plane_name, "", status);
      return;
    }

    try {
      const auto plane_service =
          naim::controller::ControllerPlaneComponentFactory().CreatePlaneService(db_path_);
      int rc = 0;
      if (type == "stop_plan") {
        rc = plane_service.StopPlane(plane_name);
      } else {
        // Best-effort cleanup of staged delegated model files before delete.
        // Scope: only this sender's folder; never the shared storage root.
        // Uses the same unified DelegatedPlaneRoot() as enqueue, so the
        // directory always matches what StageDelegatedPlanMeta wrote.
        std::string delegated_root;
        std::string plane_sender;
        try {
          naim::ControllerStore probe(db_path_);
          probe.Initialize();
          if (const auto plane = probe.LoadPlane(plane_name)) {
            plane_sender = plane->delegated_from;
            if (!plane_sender.empty()) {
              naim::ControllerStore store(db_path_);
              store.Initialize();
              const std::string storage_root = DelegatedStorageRoot(store, node_name_);
              delegated_root = DelegatedPlaneRoot(storage_root, plane_sender, plane->name);
              // Double-check the computed path stays inside <root>/delegated/<sender>.
              const std::string scope = storage_root + "/delegated/" + SlugSegment(plane_sender);
              if (delegated_root.rfind(scope, 0) != 0) {
                delegated_root.clear();
              }
            }
          }
        } catch (...) {
          delegated_root.clear();
        }
        rc = plane_service.DeletePlane(plane_name);
        if (!delegated_root.empty()) {
          std::error_code ec;
          std::filesystem::remove_all(delegated_root, ec);
          if (ec) {
            std::cerr << "delegated model cleanup failed: " << ec.message() << std::endl;
          }
        }
      }
      nlohmann::json status = BuildProxyPlanStatus(plane_name, "");
      status["action"] = type;
      status["rc"] = rc;
      SendPlanStatus(plane_name, "", status);
    } catch (const std::exception &error) {
      nlohmann::json status = nlohmann::json::object();
      status["status"] = "error";
      status["action"] = type;
      status["error"] = error.what();
      SendPlanStatus(plane_name, "", status);
    }
    return;
  }

  // ---- interaction receive side (node B) ----
  // JSON answers to our ProxyInteractionJson / SendProxyStreamStart.
  if (type == "interaction_response") {
    const auto payload = message.value("payload", nlohmann::json::object());
    const std::string request_id =
        payload.value("request_id", message.value("request_id", ""));
    if (!request_id.empty()) {
      if (payload.contains("end_state") || payload.value("stream", false)) {
        RememberProxyStreamEnd(request_id, payload.value("end_state", "done"),
                               payload.value("error", ""));
      } else if (payload.contains("event_name") || payload.contains("event")) {
        nlohmann::json frame = payload.contains("payload") ? payload.at("payload")
                                                           : nlohmann::json::object();
        RememberProxyStreamChunk(request_id,
                                 payload.value("event_name", payload.value("event", "delta")),
                                 frame);
      } else {
        RememberProxyInteractionResponse(request_id, payload);
      }
    }
    return;
  }

  if (type == "interaction_stream_chunk" || type == "interaction_stream_end") {
    const auto payload = message.value("payload", nlohmann::json::object());
    const std::string request_id =
        payload.value("request_id", message.value("request_id", ""));
    if (request_id.empty()) {
      std::cerr << type << ": request_id is empty" << std::endl;
      return;
    }
    if (type == "interaction_stream_end") {
      RememberProxyStreamEnd(request_id, payload.value("end_state", "done"),
                             payload.value("error", ""));
    } else {
      RememberProxyStreamChunk(request_id, payload.value("event_name", "delta"),
                               payload.value("payload", nlohmann::json::object()));
    }
    return;
  }

  if (type == "interaction_stream_cancel") {
    const auto payload = message.value("payload", nlohmann::json::object());
    const std::string request_id =
        payload.value("request_id", message.value("request_id", ""));
    if (!request_id.empty()) {
      std::lock_guard<std::mutex> lock(proxy_stream_mutex_);
      proxy_stream_cancelled_[request_id] = true;
    }
    return;
  }

  // Executor requests from the pair node: run the same local HTTP code
  // through the router executor (receive side, node B).
  // RCV-PT1: parse envelope + loop guard + run router executor.
  if (type == "interaction_proxy") {
    auto payload = message.value("payload", nlohmann::json::object());
    if (payload.contains("payload") && payload.at("payload").is_object() &&
        (payload.at("payload").contains("method") || payload.at("payload").contains("path"))) {
      payload = payload.at("payload");
    }
    if (payload.contains("body") && payload.at("body").is_string()) {
      const auto parsed =
          nlohmann::json::parse(payload.at("body").get<std::string>(), nullptr, false);
      if (!parsed.is_discarded() && parsed.is_object() && parsed.contains("payload") &&
          parsed.at("payload").is_object()) {
        payload = parsed.at("payload");
      }
    }
    const std::string plane_name =
        payload.value("plane_name", message.value("plane_name", ""));
    const std::string request_id =
        payload.value("request_id", message.value("request_id", ""));
    const std::string method = payload.value("method", "POST");
    const std::string path = payload.value("path", "");
    std::string body = payload.value("body", "");
    if (payload.contains("body") && !payload.at("body").is_string()) {
      body = payload.at("body").dump();
    }
    std::map<std::string, std::string> headers;
    if (payload.contains("headers") && payload.at("headers").is_object()) {
      for (const auto &[key, value] : payload.at("headers").items()) {
        if (value.is_string()) {
          headers[key] = value.get<std::string>();
        }
      }
    }
    std::map<std::string, std::string> query_params;
    if (payload.contains("query_params") && payload.at("query_params").is_object()) {
      for (const auto &[key, value] : payload.at("query_params").items()) {
        if (value.is_string()) {
          query_params[key] = value.get<std::string>();
        }
      }
    }
    nlohmann::json answer = nlohmann::json::object();
    answer["plane_name"] = plane_name;
    answer["request_id"] = request_id;
    if (request_id.empty() || path.empty()) {
      answer["status_code"] = 400;
      answer["body"] = nlohmann::json{{"status", "error"},
                                      {"code", "bad_proxy_request"},
                                      {"message", "interaction_proxy: request_id/path is empty"}}
                           .dump();
      SendProxyInteractionResponse(plane_name, request_id, answer);
      return;
    }
    try {
      naim::ControllerStore probe(db_path_);
      probe.Initialize();
      if (const auto plane = probe.LoadPlane(plane_name)) {
        // Receive-side criterion: only a staged foreign plan (delegated_from)
        // executes here. A delegated-away plan (delegated_on) must never run
        // locally — that would loop back to the pair node.
        if (plane->delegated_from.empty()) {
          answer["status_code"] = 502;
          answer["body"] = nlohmann::json{{"status", "error"},
                                          {"code", "delegated_not_local"},
                                          {"message", "plan is not staged as delegated on this node"}}
                               .dump();
          SendProxyInteractionResponse(plane_name, request_id, answer);
          return;
        }
      }
    } catch (...) {
    }
    try {
      HttpRequest proxy_request;
      proxy_request.method = method;
      proxy_request.path = path;
      proxy_request.headers = headers;
      proxy_request.headers["x-naim-pair-proxy"] = "1";
      proxy_request.query_params = query_params;
      proxy_request.body = body;
      proxy_request.remote_address = "pair-node";
      const HttpResponse upstream = ExecuteProxiedInteraction(proxy_request);
      answer["status_code"] = upstream.status_code;
      answer["body"] = upstream.body;
      answer["headers"] = upstream.headers;
    } catch (const std::exception &error) {
      answer["status_code"] = 500;
      answer["body"] = nlohmann::json{{"status", "error"},
                                      {"code", "interaction_proxy_failed"},
                                      {"message", error.what()}}
                           .dump();
    }
    SendProxyInteractionResponse(plane_name, request_id, answer);
    return;
  }

  // RCV-PT2: stream_start branch (detached thread, chunk/end relay).
  if (type == "interaction_stream_start") {
    auto payload = message.value("payload", nlohmann::json::object());
    if (payload.contains("payload") && payload.at("payload").is_object() &&
        (payload.at("payload").contains("method") || payload.at("payload").contains("path"))) {
      payload = payload.at("payload");
    }
    const std::string request_id =
        payload.value("request_id", message.value("request_id", ""));
    if (request_id.empty()) {
      std::cerr << "interaction_stream_start: request_id is empty" << std::endl;
      return;
    }
    HttpRequest proxy_request;
    proxy_request.method = payload.value("method", "POST");
    proxy_request.path = payload.value("path", "");
    proxy_request.body = payload.value("body", "");
    if (payload.contains("body") && !payload.at("body").is_string()) {
      proxy_request.body = payload.at("body").dump();
    }
    if (payload.contains("headers") && payload.at("headers").is_object()) {
      for (const auto &[key, value] : payload.at("headers").items()) {
        if (value.is_string()) {
          proxy_request.headers[key] = value.get<std::string>();
        }
      }
    }
    if (payload.contains("query_params") && payload.at("query_params").is_object()) {
      for (const auto &[key, value] : payload.at("query_params").items()) {
        if (value.is_string()) {
          proxy_request.query_params[key] = value.get<std::string>();
        }
      }
    }
    proxy_request.headers["x-naim-pair-proxy"] = "1";
    proxy_request.remote_address = "pair-node";
    std::thread([this, request_id, proxy_request]() {
      auto cancelled = std::make_shared<std::atomic<bool>>(false);
      auto is_cancelled = [this, request_id, cancelled]() {
        if (cancelled->load()) {
          return true;
        }
        std::lock_guard<std::mutex> lock(proxy_stream_mutex_);
        const auto it = proxy_stream_cancelled_.find(request_id);
        const bool remote_cancel = it != proxy_stream_cancelled_.end() && it->second;
        if (remote_cancel) {
          cancelled->store(true);
        }
        return remote_cancel;
      };
      {
        std::lock_guard<std::mutex> lock(proxy_stream_mutex_);
        proxy_stream_cancelled_[request_id] = false;
      }
      auto on_chunk = [this, request_id, is_cancelled](const std::string &event_name,
                                                    const nlohmann::json &frame) {
        if (is_cancelled()) {
          return false;
        }
        nlohmann::json out = nlohmann::json::object();
        out["type"] = "interaction_stream_chunk";
        out["request_id"] = request_id;
        nlohmann::json inner = nlohmann::json::object();
        inner["request_id"] = request_id;
        inner["event_name"] = event_name;
        inner["payload"] = frame;
        out["payload"] = std::move(inner);
        if (CurrentSession()) {
          CurrentSession()->PlanToWrite(out);
          return true;
        }
        return false;
      };
      auto on_done = [this, request_id, is_cancelled]() {
        if (is_cancelled()) {
          return false;
        }
        nlohmann::json out = nlohmann::json::object();
        out["type"] = "interaction_stream_end";
        out["request_id"] = request_id;
        nlohmann::json inner = nlohmann::json::object();
        inner["request_id"] = request_id;
        inner["end_state"] = "done";
        out["payload"] = std::move(inner);
        if (CurrentSession()) {
          CurrentSession()->PlanToWrite(out);
          return true;
        }
        return false;
      };
      bool executed = false;
      try {
        executed = ExecuteProxiedInteractionStream(proxy_request, request_id, on_chunk, on_done,
                                                   cancelled);
      } catch (...) {
        executed = false;
      }
      {
        std::lock_guard<std::mutex> lock(proxy_stream_mutex_);
        proxy_stream_cancelled_.erase(request_id);
      }
      if (!executed) {
        nlohmann::json out = nlohmann::json::object();
        out["type"] = "interaction_stream_end";
        out["request_id"] = request_id;
        nlohmann::json inner = nlohmann::json::object();
        inner["request_id"] = request_id;
        inner["end_state"] = "failed";
        inner["error"] = "interaction stream executor is not wired";
        out["payload"] = std::move(inner);
        if (CurrentSession()) {
          CurrentSession()->PlanToWrite(out);
        }
      }
    }).detach();
    return;
  }

  // redirected packages from pair (server side)
  if (type == "start_plan_meta") {
    const auto payload = message.value("payload", nlohmann::json::object());
    const std::string plane_name =
        payload.value("plane_name", message.value("plane_name", ""));
    const std::string sender_node =
        payload.value("sender_node", message.value("sender_node", ""));
    nlohmann::json bundle_json =
        payload.contains("bundle") ? payload.at("bundle") : payload;
    try {
      const auto staged = StageDelegatedPlanMeta(plane_name, sender_node, bundle_json);
      nlohmann::json status = BuildProxyPlanStatus(staged.plane_name, staged.sender_node);
      status["staged"] = nlohmann::json::object();
      status["staged"]["desired_generation"] = staged.desired_generation;
      status["staged"]["changed"] = staged.changed;
      status["staged"]["created"] = staged.created;
      status["staged"]["model_download"] = staged.model_download;
      SendPlanStatus(staged.plane_name, staged.sender_node, status);
    } catch (const std::exception &error) {
      nlohmann::json status = nlohmann::json::object();
      status["status"] = "error";
      status["error"] = error.what();
      SendPlanStatus(plane_name, sender_node, status);
    }
    return;
  }


  throw std::runtime_error("Handle unsupported package type");

}

void ControllerConnectorService::HandleError(const boost::system::error_code &ec, std::weak_ptr<Session> sender)
{
  // Only react to errors from the session we are currently using; a stale
  // session (already replaced by a reconnect) must not trigger another one.
  if (sender.lock() != _currentSession.load()) {
    return;
  }
  std::cerr << "Connector WS error: " << ec.what() << "; scheduling reconnect" << std::endl;
  connected_ = false;
  // The status loop's fallback re-arms the reconnect while this stays true;
  // Reconnect() clears it once the replacement session is posted.
  session_dead_ = true;
  Reconnect();
}

void ControllerConnectorService::Reconnect() {
  // Rate-limit reconnection to at most once per second: the async_connect
  // failure path re-enters HandleError immediately, so without this a
  // persistently down proxy would cause a tight connect/reject loop.
  std::lock_guard<std::mutex> lock(reconnect_mutex_);
  const auto now = std::chrono::steady_clock::now();
  if (now - last_reconnect_ < std::chrono::seconds(1)) {
    return;
  }
  last_reconnect_ = now;
  std::cerr << "Connector: reconnecting to proxy" << std::endl;

  try {
    // A Boost.Asio io_context enters the "stopped" state once the last
    // in-flight operation completes, and in that state newly posted
    // operations are silently dropped until restart(). The context stops
    // exactly in the reconnect window: the dying session's final recv and
    // the first refused reconnect both complete, leaving it empty. Without
    // this, every later Reconnect() would post a session whose
    // async_connect never runs — no completion, no error, no reconnect.
    if (_currentContext) {
      _currentContext->restart();
    }
    // Establish a fresh session on the same io_context, reusing the cached
    // endpoints (no blocking resolver on the io thread). A connect/handshake
    // failure re-enters HandleError, which retries with the same backoff; the
    // status loop's fallback keeps re-arming attempts in the meantime.
    auto session = std::make_shared<ProxyAsyncSession>(
      tcp::socket(*_currentContext),
      std::bind(&ControllerConnectorService::HandleMessage, this,
                std::placeholders::_1, std::placeholders::_2),
      std::bind(&ControllerConnectorService::HandleError, this,
                std::placeholders::_1, std::placeholders::_2));
    _currentSession.store(session);
    session->Start(proxy_endpoints_);
    // A replacement session is in flight: the fallback loop must not start
    // yet another one while this connect/handshake is being established.
    session_dead_ = false;
  } catch (const std::exception &error) {
    std::cerr << "Connector reconnect failed: " << error.what() << std::endl;
    session_dead_ = true;  // no session in flight; keep the fallback armed
  }
}

void ControllerConnectorService::SendNodeStatusLoop() {
  running_ = true;

  const auto interval = std::chrono::seconds(5);

  while (running_) {
    auto next_beat = std::chrono::steady_clock::now() + interval;

    // Fallback reconnector: if the current session errored (session_dead_ set
    // by HandleError), re-establish it. The event-driven HandleError->Reconnect
    // path can stall after a failed async_connect (the 1s rate limiter then
    // blocks the only re-trigger), so this loop keeps re-arming the attempt
    // while session_dead_ stays true; it ticks every 5s (longer than the
    // rate-limit window), so the retries are never suppressed. Reconnect()
    // clears the flag once the replacement is posted, so a healthy (or
    // still-establishing) session is left alone — reconnecting on every tick
    // would replace the in-flight session and lose the heartbeat that is the
    // only way to confirm liveness (chicken-and-egg).
    if (session_dead_) {
      Reconnect();
    }

    // Ensure primary endpoint is reachable before spawning proxy socket session
    if (status() == NotAvailable) {
      resolvePing();
    }

    // While the session is down or reconnecting, the (re)started proxy knows
    // nothing about this node: keep sending the status beat even when the node
    // is still (stale) Ready, so the re-established session re-registers the
    // node and re-pairing can happen. A healthy Ready node skips heartbeats —
    // it already has a live pair and the proxy already knows it.
    if (status() != Available && connected_) {
      // Interruptible short sleep so shutdown()/destruction can stop the loop
      // promptly instead of blocking for a full second.
      for (int i = 0; i < 10 && running_; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      continue;
    }

    if (auto session = _currentSession.load()) {
      naim::HostTotalTelemetryFrame state =
        naim::controller::TelemetryLiveStore::Instance().BuildTotalWorkload();

      // Report load consistent with isOverload() so the proxy can classify the
      // node as overloaded (load > 0.5) and pair it with a free node. The test
      // seam NAIM_LOAD_OVERRIDE pins the reported load and bypasses telemetry.
      const float telemetry_load = std::max(state.cpu, state.gpu);
      const std::optional<float> override_load = LoadOverrideFromEnv();
      const float load = override_load.has_value()
          ? *override_load
          : (isOverload() ? 0.9f : telemetry_load);

      nlohmann::json heartbeat_payload;
      heartbeat_payload["type"] = "status";
      heartbeat_payload["node_name"] = node_name_;
      heartbeat_payload["load"] = load;
      // Positive liveness marker: the proxy treats ping > 0 as "node is active".
      heartbeat_payload["ping"] = 1;
      heartbeat_payload["status"] = SerializeHostTotalStatusJson(state);

      session->PlanToWrite(heartbeat_payload);
    }

    // Interruptible sleep: wake every 100ms to honor running_ (shutdown),
    // so destruction can join this thread promptly (no 5s/60s block).
    while (running_ && std::chrono::steady_clock::now() < next_beat) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }
}

ControllerConnectorService::DelegatedPlanStageResult
ControllerConnectorService::StageDelegatedPlanMeta(const std::string &plane_name,
                                                   const std::string &sender_node,
                                                   const nlohmann::json &bundle_json) {
  if (plane_name.empty()) {
    throw std::runtime_error("StageDelegatedPlanMeta: plane_name is empty");
  }
  if (!bundle_json.is_object()) {
    throw std::runtime_error("StageDelegatedPlanMeta: bundle payload must be an object");
  }
  const naim::PlaneMigrationBundle bundle =
      naim::DserializePlaneMigrationBundleJson(bundle_json.dump());
  if (bundle.desired_state_v2_json.empty()) {
    throw std::runtime_error("StageDelegatedPlanMeta: desired_state_v2 is empty");
  }
  naim::DesiredState incoming;
  try {
    incoming = naim::DeserializeDesiredStateJson(bundle.desired_state_v2_json);
  } catch (const std::exception &error) {
    throw std::runtime_error(
        std::string("StageDelegatedPlanMeta: invalid desired_state_v2: ") + error.what());
  }
  if (incoming.plane_name.empty()) {
    incoming.plane_name = plane_name;
  }
  if (incoming.plane_name != plane_name) {
    throw std::runtime_error("StageDelegatedPlanMeta: envelope plane_name mismatch");
  }
  naim::ControllerStore store(db_path_);
  store.Initialize();
  const auto current_state = store.LoadDesiredState(plane_name);
  const bool created = !current_state.has_value();
  const bool changed = created || !DesiredStatesEqualForDelegation(*current_state, incoming);
  const int next_generation =
      std::max(store.LoadDesiredGeneration(plane_name).value_or(0), bundle.desired_generation) + 1;
  const std::string sender_user =
      bundle.owner_surface.has_value() ? bundle.owner_surface->username : std::string{};
  nlohmann::json model_download = nlohmann::json::object();
  model_download["status"] = "skipped";
  if (changed) {
    store.ReplaceDesiredState(incoming, next_generation, 0);
    store.ClearSchedulerPlaneRuntime(plane_name);
    store.ReplaceRolloutActions(plane_name, next_generation, {});
    for (const auto &skill : bundle.skills) {
      if (!skill.id.empty()) {
        store.UpsertSkillsFactorySkill(skill);
      }
    }
    for (const auto &binding : bundle.skill_bindings) {
      if (!binding.skill_id.empty()) {
        naim::PlaneSkillBindingRecord staged = binding;
        staged.plane_name = plane_name;
        store.UpsertPlaneSkillBinding(staged);
      }
    }
    if (incoming.knowledge.has_value() && !incoming.knowledge->service_id.empty()) {
      naim::DesiredState patched = incoming;
      patched.knowledge->service_id =
          DelegatedKnowledgeServiceId(incoming.knowledge->service_id, sender_node, plane_name);
      store.ReplaceDesiredState(patched, next_generation, 0);
    }
    const std::string storage_root = DelegatedStorageRoot(store, node_name_);
    model_download = EnqueueDelegatedModelDownload(db_path_, incoming, plane_name, storage_root,
                                                   sender_node, sender_user);
  }
  store.UpdatePlaneDelegatedFrom(plane_name, sender_node);
  naim::EventRecord event;
  event.plane_name = plane_name;
  event.category = "plane";
  event.event_type = created ? "delegated-created" : "delegated-staged";
  event.severity = "info";
  event.message = changed ? "staged delegated plan meta" : "delegated plan meta unchanged";
  event.payload_json = nlohmann::json({{"sender_node", sender_node},
                                       {"sender_user", sender_user},
                                       {"desired_generation", bundle.desired_generation},
                                       {"next_generation", next_generation},
                                       {"changed", changed},
                                       {"model_download", model_download}})
                           .dump();
  store.AppendEvent(event);
  DelegatedPlanStageResult result;
  result.plane_name = plane_name;
  result.sender_node = sender_node;
  result.desired_generation = next_generation;
  result.changed = changed;
  result.created = created;
  result.model_download = model_download;
  return result;
}

namespace {

int DelegatedProgressPercent(std::uintmax_t done, const std::optional<std::uintmax_t> &total) {
  if (!total.has_value() || *total == 0) {
    return -1;
  }
  const double ratio = static_cast<double>(done) / static_cast<double>(*total);
  int percent = static_cast<int>(ratio * 100.0);
  if (percent < 0) {
    percent = 0;
  }
  if (percent > 100) {
    percent = 100;
  }
  return percent;
}

}  // namespace

nlohmann::json ControllerConnectorService::BuildProxyPlanStatus(
    const std::string &plane_name, const std::string &sender_node) const {
  nlohmann::json payload = nlohmann::json::object();
  payload["plane_name"] = plane_name;
  payload["sender_node"] = sender_node;
  payload["node_name"] = node_name_;
  nlohmann::json transfer = nlohmann::json::object();
  transfer["jobs"] = nlohmann::json::array();
  nlohmann::json local = nlohmann::json::object();
  std::string phase = "deploying";
  int total = 0;
  int done = 0;
  bool any_failed = false;
  std::string first_error;
  try {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    if (const auto plane = store.LoadPlane(plane_name)) {
      local["state"] = plane->state;
      local["generation"] = plane->generation;
      local["applied_generation"] = plane->applied_generation;
      local["delegated_from"] = plane->delegated_from;
    }
    for (const auto &job : store.LoadModelLibraryDownloadJobs()) {
      if (job.hidden) {
        continue;
      }
      // Unified slugged match with raw-name fallback for pre-unification jobs.
      if (!DelegatedRootMatchesPlane(job.target_root, "", sender_node, plane_name)) {
        continue;
      }
      ++total;
      nlohmann::json item = nlohmann::json::object();
      item["job_id"] = job.id;
      item["model_id"] = job.model_id;
      item["status"] = job.status;
      item["phase"] = job.phase;
      item["target_root"] = job.target_root;
      item["bytes_done"] = job.bytes_done;
      if (job.bytes_total.has_value()) {
        item["bytes_total"] = *job.bytes_total;
      } else {
        item["bytes_total"] = nullptr;
      }
      item["progress_percent"] = DelegatedProgressPercent(job.bytes_done, job.bytes_total);
      item["error"] = job.error_message;
      if (job.status == "completed") {
        ++done;
      } else if (job.status == "failed") {
        any_failed = true;
        if (first_error.empty()) {
          first_error = job.error_message.empty() ? ("download job " + job.id + " failed")
                                                   : job.error_message;
        }
      }
      transfer["jobs"].push_back(std::move(item));
    }
  } catch (const std::exception &error) {
    payload["error"] = error.what();
  }
  transfer["total"] = total;
  transfer["done"] = done;
  const std::string local_state = local.value("state", std::string{});
  payload["transfer"] = std::move(transfer);
  payload["local"] = std::move(local);
  if (any_failed) {
    phase = "failed";
    payload["error"] = first_error;
  } else if (total > 0 && done < total) {
    phase = "transferring";
  } else if (local_state == "running") {
    phase = "running";
  } else {
    phase = "deploying";
  }
  payload["phase"] = phase;
  return payload;
}

nlohmann::json ControllerConnectorService::BuildDelegatedDownloadStatus(
    const std::string &sender_filter) const {
  nlohmann::json payload = nlohmann::json::object();
  payload["node_name"] = node_name_;
  payload["jobs"] = nlohmann::json::array();
  try {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    for (const auto &job : store.LoadModelLibraryDownloadJobs()) {
      if (job.hidden) {
        continue;
      }
      if (!DelegatedRootMatchesPlane(job.target_root, "", sender_filter, "")) {
        continue;
      }
      nlohmann::json item = nlohmann::json::object();
      item["job_id"] = job.id;
      item["model_id"] = job.model_id;
      item["status"] = job.status;
      item["phase"] = job.phase;
      item["target_root"] = job.target_root;
      item["target_paths"] = job.target_paths;
      item["bytes_done"] = job.bytes_done;
      if (job.bytes_total.has_value()) {
        item["bytes_total"] = *job.bytes_total;
      } else {
        item["bytes_total"] = nullptr;
      }
      item["progress_percent"] = DelegatedProgressPercent(job.bytes_done, job.bytes_total);
      item["error"] = job.error_message;
      item["error_message"] = job.error_message;
      payload["jobs"].push_back(std::move(item));
    }
  } catch (const std::exception &error) {
    payload["error"] = error.what();
  }
  return payload;
}

// ???
void ControllerConnectorService::SendDelegatedStatusLoop() {
  const auto interval = std::chrono::seconds(30);
  while (running_) {
    const auto next_beat = std::chrono::steady_clock::now() + interval;
    if (CurrentSession()) {
      try {
        naim::ControllerStore store(db_path_);
        store.Initialize();
        std::map<std::string, std::vector<std::string>> planes_by_sender;
        for (const auto &plane : store.LoadPlanes()) {
          if (!plane.delegated_from.empty()) {
            planes_by_sender[plane.delegated_from].push_back(plane.name);
          }
        }
        for (const auto &[sender, planes] : planes_by_sender) {
          for (const auto &plane_name : planes) {
            nlohmann::json payload = BuildProxyPlanStatus(plane_name, sender);
            payload["status"] = "delegated-download";
            nlohmann::json envelope = nlohmann::json::object();
            envelope["type"] = "plan_status";
            envelope["plane_name"] = plane_name;
            envelope["sender_node"] = sender;
            envelope["payload"] = std::move(payload);
            CurrentSession()->PlanToWrite(envelope);
          }
        }
      } catch (const std::exception &error) {
        std::cerr << "SendDelegatedStatusLoop failed: " << error.what() << std::endl;
      }
    }
    std::this_thread::sleep_until(next_beat);
  }
}

void ControllerConnectorService::SavePlanMetaData(const std::string &plane_name,
                                                   const std::string &sender_node,
                                                   const nlohmann::json &payload) {
  StageDelegatedPlanMeta(plane_name, sender_node, payload);
}

void ControllerConnectorService::SavePlanMetaData(const nlohmann::json &payload) {
  std::string plane_name = payload.value("plane_name", payload.value("name", ""));
  std::string sender_node;
  nlohmann::json bundle_json = payload;
  if (payload.contains("payload") && payload.at("payload").is_object()) {
    const auto &inner = payload.at("payload");
    if (plane_name.empty()) {
      plane_name = inner.value("plane_name", inner.value("name", ""));
    }
    sender_node = inner.value("sender_node", sender_node);
    bundle_json = inner.contains("bundle") ? inner.at("bundle") : inner;
  }
  if (plane_name.empty() && bundle_json.is_object() && bundle_json.contains("plane") &&
      bundle_json.at("plane").is_object()) {
    plane_name = bundle_json.at("plane").value("name", plane_name);
  }
  SavePlanMetaData(plane_name, sender_node, bundle_json);
}

void ControllerConnectorService::SendPlanStatus(const std::string &plane_name,
                                                 const std::string &sender_node,
                                                 const nlohmann::json &status) {
  if (!CurrentSession()) {
    return;
  }
  nlohmann::json envelope = nlohmann::json::object();
  envelope["type"] = "plan_status";
  envelope["plane_name"] = plane_name;
  envelope["sender_node"] = sender_node;
  envelope["payload"] = status;
  CurrentSession()->PlanToWrite(envelope);
}

bool ControllerConnectorService::IsDelegatedPlane(const std::string &plane_name) const {
  if (plane_name.empty()) {
    return false;
  }
  try {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    const auto plane = store.LoadPlane(plane_name);
    if (!plane.has_value()) {
      return false;
    }
    // Redirect criterion: this node delegated the plan away (holds delegated_on).
    // A holder (delegated_from) must execute locally, never redirect back.
    return !plane->delegated_on.empty();
  } catch (...) {
    return false;
  }
}

bool ControllerConnectorService::IsStagedForeignPlane(const std::string &plane_name) const {
  if (plane_name.empty()) {
    return false;
  }
  try {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    const auto plane = store.LoadPlane(plane_name);
    if (!plane.has_value()) {
      return false;
    }
    return !plane->delegated_from.empty();
  } catch (...) {
    return false;
  }
}

HttpResponse ControllerConnectorService::ProxyInteractionJson(
    const std::string &plane_name, const std::string &method, const std::string &path,
    const std::string &body, const std::map<std::string, std::string> &headers,
    const std::map<std::string, std::string> &query_params) const {
  if (!CurrentSession()) {
    HttpResponse response;
    response.status_code = 502;
    response.content_type = "application/json";
    response.body = nlohmann::json{{"status", "error"},
                                   {"code", "pair_unreachable"},
                                   {"message", "no open pair session for interaction proxy"}}
                        .dump();
    response.headers["Content-Type"] = response.content_type;
    return response;
  }
  std::string request_id;
  {
    std::lock_guard<std::mutex> lock(proxy_interaction_mutex_);
    request_id = "proxy-" + std::to_string(++proxy_interaction_counter_) + "-" + plane_name;
  }
  nlohmann::json envelope = nlohmann::json::object();
  envelope["type"] = "interaction_proxy";
  envelope["plane_name"] = plane_name;
  envelope["request_id"] = request_id;
  nlohmann::json payload = nlohmann::json::object();
  payload["plane_name"] = plane_name;
  payload["request_id"] = request_id;
  payload["method"] = method;
  payload["path"] = path;
  payload["body"] = body;
  payload["headers"] = headers;
  payload["query_params"] = query_params;
  envelope["payload"] = std::move(payload);
  CurrentSession()->PlanToWrite(envelope);

  nlohmann::json answer;
  {
    std::unique_lock<std::mutex> lock(proxy_interaction_mutex_);
    const bool ready = proxy_interaction_cv_.wait_for(
        lock, std::chrono::seconds(120), [&] {
          return proxy_interaction_responses_.find(request_id) !=
                 proxy_interaction_responses_.end();
        });
    if (!ready) {
      HttpResponse response;
      response.status_code = 504;
      response.content_type = "application/json";
      response.body = nlohmann::json{{"status", "error"},
                                     {"code", "pair_timeout"},
                                     {"message", "pair node did not answer interaction in time"}}
                          .dump();
      response.headers["Content-Type"] = response.content_type;
      return response;
    }
    answer = std::move(proxy_interaction_responses_[request_id]);
    proxy_interaction_responses_.erase(request_id);
  }
  HttpResponse response;
  response.status_code = answer.value("status_code", 502);
  response.body = answer.value("body", std::string{});
  if (answer.contains("headers") && answer.at("headers").is_object()) {
    for (const auto &[key, value] : answer.at("headers").items()) {
      if (value.is_string()) {
        response.headers[key] = value.get<std::string>();
      }
    }
  }
  const auto content_it = response.headers.find("Content-Type");
  response.content_type =
      content_it != response.headers.end() ? content_it->second : "application/json";
  return response;
}

void ControllerConnectorService::SetInteractionProxyExecutor(
    InteractionProxyExecutorFn executor) {
  interaction_proxy_executor_ = std::move(executor);
}

HttpResponse ControllerConnectorService::ExecuteProxiedInteraction(const HttpRequest& request) {
  if (!interaction_proxy_executor_) {
    HttpResponse response;
    response.status_code = 501;
    response.content_type = "application/json";
    response.body = nlohmann::json{{"status", "error"},
                                   {"code", "interaction_proxy_not_wired"},
                                   {"message", "interaction proxy executor is not wired"}}
                        .dump();
    response.headers["Content-Type"] = response.content_type;
    return response;
  }
  return interaction_proxy_executor_(request);
}

void ControllerConnectorService::SetLocalPlaneCreateExecutor(
    LocalPlaneCreateFn executor) {
  local_plane_create_executor_ = std::move(executor);
}

HttpResponse ControllerConnectorService::ExecuteLocalPlaneCreate(
    const std::string& db_path, const std::string& artifacts_root,
    const HttpRequest& request) {
  if (!local_plane_create_executor_) {
    HttpResponse response;
    response.status_code = 501;
    response.content_type = "application/json";
    response.body = nlohmann::json{{"status", "error"},
                                   {"code", "local_plane_create_not_wired"},
                                   {"message", "local plane create executor is not wired"}}
                        .dump();
    response.headers["Content-Type"] = response.content_type;
    return response;
  }
  return local_plane_create_executor_(db_path, artifacts_root, request);
}

void ControllerConnectorService::SetInteractionStreamExecutor(
    std::function<bool(const HttpRequest&, const std::string&, InteractionStreamChunkFn,
                       InteractionStreamDoneFn, std::shared_ptr<std::atomic<bool>>)>
        executor) {
  interaction_stream_executor_ = std::move(executor);
}

bool ControllerConnectorService::ExecuteProxiedInteractionStream(
    const HttpRequest& request, const std::string& request_id, InteractionStreamChunkFn on_chunk,
    InteractionStreamDoneFn on_done, std::shared_ptr<std::atomic<bool>> cancelled) {
  if (!interaction_stream_executor_) {
    return false;
  }
  return interaction_stream_executor_(request, request_id, std::move(on_chunk),
                                      std::move(on_done), std::move(cancelled));
}

void ControllerConnectorService::SendProxyInteractionResponse(
    const std::string& plane_name, const std::string& request_id,
    const nlohmann::json& answer) {
  if (!CurrentSession()) {
    return;
  }
  nlohmann::json envelope = nlohmann::json::object();
  envelope["type"] = "interaction_response";
  envelope["plane_name"] = plane_name;
  envelope["request_id"] = request_id;
  envelope["payload"] = answer;
  CurrentSession()->PlanToWrite(envelope);
}

void ControllerConnectorService::RememberProxyStreamChunk(
    const std::string& request_id, const std::string& event_name,
    const nlohmann::json& payload) {
  {
    std::lock_guard<std::mutex> lock(proxy_stream_mutex_);
    ProxyStreamFrame frame;
    frame.ended = false;
    frame.event_name = event_name;
    frame.payload = payload;
    proxy_stream_frames_[request_id].push_back(std::move(frame));
  }
  proxy_stream_cv_.notify_all();
}

void ControllerConnectorService::RememberProxyStreamEnd(const std::string& request_id,
                                                        const std::string& end_state,
                                                        const std::string& error) {
  {
    std::lock_guard<std::mutex> lock(proxy_stream_mutex_);
    ProxyStreamFrame frame;
    frame.ended = true;
    frame.end_state = end_state;
    frame.error = error;
    proxy_stream_frames_[request_id].push_back(std::move(frame));
  }
  proxy_stream_cv_.notify_all();
}

bool ControllerConnectorService::WaitProxyStreamFrame(
    const std::string& request_id, std::string& event_name, nlohmann::json& payload,
    bool& stream_ended, std::string& end_state, std::string& error,
    std::chrono::milliseconds timeout) const {
  std::unique_lock<std::mutex> lock(proxy_stream_mutex_);
  const bool ready = proxy_stream_cv_.wait_for(lock, timeout, [&] {
    const auto it = proxy_stream_frames_.find(request_id);
    return it != proxy_stream_frames_.end() && !it->second.empty();
  });
  if (!ready) {
    return false;
  }
  ProxyStreamFrame frame = std::move(proxy_stream_frames_[request_id].front());
  proxy_stream_frames_[request_id].pop_front();
  if (proxy_stream_frames_[request_id].empty()) {
    proxy_stream_frames_.erase(request_id);
  }
  stream_ended = frame.ended;
  event_name = frame.event_name;
  payload = frame.payload;
  end_state = frame.end_state;
  error = frame.error;
  return true;
}

void ControllerConnectorService::CancelProxyStream(const std::string& request_id) {
  {
    std::lock_guard<std::mutex> lock(proxy_stream_mutex_);
    proxy_stream_cancelled_[request_id] = true;
    ProxyStreamFrame frame;
    frame.ended = true;
    frame.end_state = "cancelled";
    proxy_stream_frames_[request_id].push_back(std::move(frame));
  }
  proxy_stream_cv_.notify_all();
  if (CurrentSession()) {
    nlohmann::json envelope = nlohmann::json::object();
    envelope["type"] = "interaction_stream_cancel";
    envelope["request_id"] = request_id;
    nlohmann::json payload = nlohmann::json::object();
    payload["request_id"] = request_id;
    envelope["payload"] = std::move(payload);
    CurrentSession()->PlanToWrite(envelope);
  }
}

std::string ControllerConnectorService::SendProxyStreamStart(
    const std::string& plane_name, const std::string& method, const std::string& path,
    const std::string& body, const std::map<std::string, std::string>& headers,
    const std::map<std::string, std::string>& query_params) {
  std::string request_id;
  {
    std::lock_guard<std::mutex> lock(proxy_interaction_mutex_);
    request_id = "proxy-stream-" + std::to_string(++proxy_interaction_counter_) + "-" +
                 plane_name;
  }
  if (CurrentSession()) {
    nlohmann::json envelope = nlohmann::json::object();
    envelope["type"] = "interaction_stream_start";
    envelope["plane_name"] = plane_name;
    envelope["request_id"] = request_id;
    nlohmann::json payload = nlohmann::json::object();
    payload["plane_name"] = plane_name;
    payload["request_id"] = request_id;
    payload["method"] = method;
    payload["path"] = path;
    payload["body"] = body;
    payload["headers"] = headers;
    payload["query_params"] = query_params;
    envelope["payload"] = std::move(payload);
    CurrentSession()->PlanToWrite(envelope);
  }
  return request_id;
}

bool ControllerConnectorService::ProxyStreamToSocket(
    naim::platform::SocketHandle client_fd, const std::string& plane_name,
    const HttpRequest& request) {
  const std::string proxy_request_id =
      SendProxyStreamStart(plane_name, request.method, request.path, request.body,
                           request.headers, request.query_params);
  const auto headers =
      naim::controller::InteractionRequestContractSupport{}.BuildInteractionResponseHeaders(
          proxy_request_id);
  if (!naim::controller::ControllerNetworkManager::SendSseHeaders(client_fd, headers)) {
    CancelProxyStream(proxy_request_id);
    naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
    return false;
  }
  const naim::controller::InteractionSseFrameBuilder frame_builder;
  // Bounded wait: a dead pair must surface as an error frame, not a hang.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
  int idle_rounds = 0;
  bool terminal = false;
  while (std::chrono::steady_clock::now() < deadline) {
    std::string event_name;
    nlohmann::json payload = nlohmann::json::object();
    bool stream_ended = false;
    std::string end_state;
    std::string error;
    if (!WaitProxyStreamFrame(proxy_request_id, event_name, payload, stream_ended, end_state,
                              error, std::chrono::seconds(60))) {
      if (++idle_rounds >= 9) {
        (void)naim::controller::ControllerNetworkManager::SendAll(
            client_fd, frame_builder.BuildEventFrame(
                           "error", nlohmann::json{{"end_state", "timeout"},
                                                   {"error", "pair stream timed out"}}));
        CancelProxyStream(proxy_request_id);
        break;
      }
      continue;
    }
    idle_rounds = 0;
    if (stream_ended) {
      terminal = (end_state == "done");
      if (end_state == "done") {
        (void)naim::controller::ControllerNetworkManager::SendAll(
            client_fd, frame_builder.BuildDoneFrame());
      } else {
        (void)naim::controller::ControllerNetworkManager::SendAll(
            client_fd, frame_builder.BuildEventFrame(
                           "error", nlohmann::json{{"end_state", end_state}, {"error", error}}));
      }
      break;
    }
    if (!naim::controller::ControllerNetworkManager::SendAll(
            client_fd, frame_builder.BuildEventFrame(event_name, payload))) {
      CancelProxyStream(proxy_request_id);
      break;
    }
  }
  {
    std::lock_guard<std::mutex> lock(proxy_stream_mutex_);
    proxy_stream_frames_.erase(proxy_request_id);
    proxy_stream_cancelled_.erase(proxy_request_id);
  }
  naim::controller::ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
  return terminal;
}

void ControllerConnectorService::RememberProxyInteractionResponse(
    const std::string &request_id, const nlohmann::json &response) {
  {
    std::lock_guard<std::mutex> lock(proxy_interaction_mutex_);
    proxy_interaction_responses_[request_id] = response;
  }
  proxy_interaction_cv_.notify_all();
}

}  // namespace naim::controller