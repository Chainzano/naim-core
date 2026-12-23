#include "naim/api/server/controller_serve_support.h"
#include "naim/api/campus/campus_http_service.h"
#include "naim/api/training/training_controller_http.h"
#include "naim/control/campus/campus_plane_office_client.h"
#include "naim/control/campus/campus_rollout_service.h"
#include "naim/control/notifications/email_service.h"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

#include "naim/api/http/controller_listener_policy.h"
#include "naim/api/host/release_rollout_http_service.h"
#include "naim/api/http/route_list.h"
#include "naim/api/interaction/interaction_http_executor_factory.h"
#include "naim/api/plane/plane_rendering_http_service.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/interaction/interaction_conversation_service.h"
#include "naim/control/interaction/interaction_request_identity_support.h"
#include "naim/control/interaction/interaction_sse_frame_builder.h"
#include "naim/api/server/controller_knowledge_maintenance_service.h"
#include "naim/http/controller_network_manager.h"
#include "naim/http/controller_request_context.h"

#include "naim/api/communication/communication_http_service.h"
#include "naim/api/delegation/controller_connector_service.h"
#include "naim/api/delegation/gossip_http_route_handler.h"
#include "naim/api/delegation/leader_route.h"
#include "naim/control/delegation/leader_pairing.h"
#include "naim/control/planning/controller_self_state.h"
#include "naim/control/planning/gossip_network_snapshot_source.h"
#include "naim/control/planning/gossip_service.h"
#include "naim/control/planning/network_leader_state.h"
#include "naim/http/controller_http_transport.h"
#include "naim/planning/network_leader_election.h"
#include "naim/planning/network_snapshot.h"
#include "naim/planning/node_selection_config.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/skills/skill_authoring_service.h"
#include "naim/http/http_message_support.h"

namespace naim::controller::serve_support {

using nlohmann::json;
using SocketHandle = naim::platform::SocketHandle;

int ServeControllerHttp(
    const std::string &db_path, const std::string &artifacts_root,
    const std::string &listen_host, int listen_port,
    const std::optional<std::string> &internal_listen_host,
    CommunicationHttpService* communication_service,
    AuthSupportService &auth_support, AuthHttpService &auth_http_service,
    InteractionHttpService &interaction_http_service,
   ControllerConnectorService* connector_service,
    HostdHttpService &hostd_http_service,
    BundleHttpService &bundle_http_service,
    ModelLibraryHttpService &model_library_http_service,
    TrainingService &training_service,
    KnowledgeVaultHttpService &knowledge_vault_http_service,
    PlaneHttpService &plane_http_service,
    SkillsFactoryHttpService &skills_factory_http_service,
    ReadModelService &read_model_service,
    ReadModelHttpService &read_model_http_service,
    SchedulerHttpService &scheduler_http_service,
    IAssignmentOrchestrationService &assignment_orchestration_service,
    const ControlNodeSettings &settings, TelemetryLiveStore &telemetry,
    std::stop_token stop) {
  // Move MCP keys into the access key table before the first request, so
  // the REST API accepts them too.
  { McpKeys access_keys(db_path); }
  // Change stored plane records with removed placement fields before the
  // first request loads them.
  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    store.UpgradeStoredNodeRoles();
    const int upgraded = store.UpgradeStoredPlacement();
    if (upgraded > 0)
      std::cout << "Stored placement upgrade: " << upgraded << " plane records\n";
  }
  std::jthread training_worker;
  const auto start_training_worker = [&] {
    training_worker = std::jthread(
        [&training_service, db_path, artifacts_root](std::stop_token stop) {
          while (!stop.stop_requested()) {
            try {
              training_service.PumpWorkflows(db_path, artifacts_root);
            } catch (const std::exception& error) {
              std::cerr << "Training workflow: " << error.what() << "\n";
            }
            for (int step = 0; step < 20 && !stop.stop_requested(); ++step)
              std::this_thread::sleep_for(std::chrono::milliseconds(100));
          }
        });
  };
  std::jthread email_worker([db_path, &settings](std::stop_token stop) {
    while (!stop.stop_requested()) {
      try { EmailService(db_path, settings.control.mail, settings.control.links).Pump(); }
      catch (const std::exception&) { std::cerr << "Email notification worker unavailable\n"; }
      for (int step=0; step<20 && !stop.stop_requested(); ++step)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });
  // Rollouts of the campus order desk: the next wave of each rollout that is
  // due goes to the offices of its planes.
  std::jthread campus_rollout_worker([db_path, &settings](std::stop_token stop) {
    const CampusPlaneOfficeClient offices(db_path, settings.control.node_names);
    while (!stop.stop_requested()) {
      try {
        CampusRolloutService rollouts(db_path, offices);
        while (!stop.stop_requested() &&
               rollouts.Pump(std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count())) {
        }
      } catch (const std::exception& error) {
        std::cerr << "Campus rollout worker: " << error.what() << "\n";
      }
      for (int step = 0; step < 10 && !stop.stop_requested(); ++step)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });
  // Background skill creation jobs: a model loop per job through the plane
  // interaction path.
  SkillAuthoringWorker skill_authoring_worker(
      db_path, [&interaction_http_service, db_path](
                   const naim::SkillAuthoringJobRecord& job,
                   const std::shared_ptr<SkillAuthoring>& authoring) {
        interaction_http_service.RunSkillAuthoringJob(db_path, job, authoring);
      },
      settings.control.skills.authoring_workers);
  skill_authoring_worker.Start();
  ControllerHealthService controller_health_service;

  std::vector<std::unique_ptr<IControllerHttpRouteHandler>> pre_auth_handlers;
  pre_auth_handlers.push_back(std::make_unique<AuthHttpRouteHandler>(auth_http_service));
  pre_auth_handlers.push_back(std::make_unique<ReleaseRolloutHttpService>(auth_support, settings));
  pre_auth_handlers.push_back(std::make_unique<PlaneRenderingHttpService>(auth_support, settings));
  pre_auth_handlers.push_back(std::make_unique<HostdHttpRouteHandler>(hostd_http_service));
  pre_auth_handlers.push_back(std::make_unique<TrainingControllerExchangeRouteHandler>());

  pre_auth_handlers.push_back(std::make_unique<CommunicationServiceHandler>(
    *communication_service));

  // L2 membership source: background gossip over the whole controller network
  // (replacing the host-local peer discovery as the membership source).
  // Identity + endpoint are operator-configured; the bootstrap seed is the
  // operator's list of controllers to reach first (NAIM_CONTROLLER_GOSIP_SEEDS).
  // With no seed a node stays isolated (it knows only itself) until a peer
  // contacts it, so this changes no current behavior.
  const char* gossip_env_name = std::getenv("NAIM_CONTROLLER_NAME");
  const std::string gossip_controller_name =
      (gossip_env_name && *gossip_env_name) ? gossip_env_name : "naim-controller";
  // Advertised URL: how OTHER controllers reach this one. Prefer the operator's
  // internal controller URL; fall back to the listen endpoint (may be
  // loopback-only, so set NAIM_CONTROLLER_URL in a real deployment).
  const char* gossip_env_url = std::getenv("NAIM_CONTROLLER_URL");
  const std::string gossip_controller_url =
      (gossip_env_url && *gossip_env_url)
          ? gossip_env_url
          : "http://" + listen_host + ":" + std::to_string(listen_port);
  // Bootstrap seed: "name=url,name=url" of the controllers to reach first.
  const char* gossip_env_seeds = std::getenv("NAIM_CONTROLLER_GOSIP_SEEDS");
  const naim::GossipView gossip_seed = naim::ParseGossipSeed(
      (gossip_env_seeds && *gossip_env_seeds) ? gossip_env_seeds : std::string{});
  // Operator policy overrides (settings table `controller_policy.v1`, JSON
  // partial overrides). Absent or malformed -> compile-time defaults, so an
  // operator can override exactly one knob without touching the others.
  naim::ControllerStore policy_store(db_path);
  policy_store.Initialize();
  nlohmann::json policy_overrides;
  if (const auto policy_setting =
          policy_store.LoadControllerSetting(naim::kPolicyOverridesSettingKey);
      policy_setting.has_value()) {
    try {
      policy_overrides = nlohmann::json::parse(*policy_setting);
    } catch (const std::exception&) {
      policy_overrides = nlohmann::json::object();
    }
  }
  naim::NodeSelectionPolicyConfig policy_config;
  naim::LeaderPairingPolicyConfig pairing_policy_config;
  naim::GossipCadenceConfig gossip_cadence;
  naim::PlaneExecutorPolicyConfig plane_executors_policy;
  naim::ReadPolicyOverrides(policy_overrides, &policy_config,
                            &pairing_policy_config, &gossip_cadence,
                            &plane_executors_policy);
  naim::ControllerStore gossip_store(db_path);
  gossip_store.Initialize();
  auto gossip_service = std::make_unique<GossipService>(
      gossip_controller_name, gossip_controller_url,
      [](const std::string& url, const nlohmann::json& my_view)
          -> nlohmann::json {
        try {
          const auto target = ParseControllerEndpointTarget(url);
          const auto response = SendControllerHttpRequest(
              target, "POST", "/api/v1/gossip/exchange", my_view.dump(),
              {{"Content-Type", "application/json"}}, 2000);
          return nlohmann::json::parse(response.body);
        } catch (const std::exception&) {
          return nlohmann::json::object();  // unreachable peer: skipped
        }
      },
      [&gossip_store, controller_name = gossip_controller_name,
       policy_config]() -> naim::NodeState {
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch())
                             .count();
        return BuildLocalControllerSelfState(
            gossip_store, controller_name, now,
            policy_config.max_snapshot_age_ms, policy_config.overload_threshold);
      },
      /*interval_ms=*/gossip_cadence.interval_ms,
      /*peers_per_round=*/gossip_cadence.peers_per_round,
      gossip_seed);
  gossip_service->Start();
  // Network snapshot source + leader persistence: a background worker re-elects
  // the least-loaded controller from the gossiped snapshot and PERSISTS the
  // winner (controller_settings), so leadership survives a restart instead of
  // flapping. The leader thread uses its OWN ControllerStore (a separate SQLite
  // connection) so it never shares the gossip thread's store. Declared before
  // network_leader_worker so it outlives the worker's join (reverse order).
  naim::ControllerStore network_leader_store(db_path);
  network_leader_store.Initialize();
  // The validated peer-load reports (delegation capabilities exchange) feed
  // the snapshot source: a fresh validated report wins over a peer's
  // gossiped self-report, so the exchange data reaches the election and the
  // delegation-target selection.
  naim::NodeLoadRegistry* peer_load_registry =
      connector_service != nullptr
          ? &connector_service->delegation().peer_loads()
          : nullptr;
  auto network_snapshot_source = std::make_unique<GossipNetworkSnapshotSource>(
      network_leader_store, gossip_controller_name, *gossip_service,
      policy_config, peer_load_registry);
  auto network_leader_state = std::make_unique<NetworkLeaderState>(
      gossip_controller_name);
  network_leader_state->Load(network_leader_store);
  // Leader-election integration: the campus read model reports the elected
  // network leader so Fabri clients can see who owns delegation routing. The
  // provider is only reachable while the HTTP server below lives.
  read_model_http_service.SetCampusNetworkLeaderProvider(
      [leader_state = network_leader_state.get()]() {
        return leader_state->CurrentLeader();
      });
  std::jthread network_leader_worker;
  network_leader_worker = std::jthread(
      [source = network_snapshot_source.get(),
       leader = network_leader_state.get(), &network_leader_store,
       controller_name = gossip_controller_name](std::stop_token stop) {
        while (!stop.stop_requested()) {
          try {
            const auto now =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count();
            const auto snapshot = naim::CollectNetworkSnapshot(
                *source, controller_name, now);
            // Persist the latest view (only the newest capture is kept, no
            // history), then reconcile the leader from it.
            network_leader_store.SaveLatestNetworkSnapshot(snapshot);
            leader->Reconcile(network_leader_store, snapshot);
          } catch (const std::exception& error) {
            std::cerr << "network leader: " << error.what() << "\n";
          }
          for (int step = 0; step < 20 && !stop.stop_requested(); ++step)
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
      });
  // L2 dynamic delegation (pre-auth, controller-to-controller): the leader's
  // target-query/confirm routes and the target-side network-pair route, plus
  // the follower-side leader pairing resolver wired into the task delegation
  // service. This is the dynamic replacement for the administrator-assigned
  // delegate list: a full controller asks the elected leader whom to delegate
  // to, pairs with the proposed controller, and the existing delegation
  // mechanism (capabilities -> reserve -> execute) then runs unchanged.
  if (connector_service != nullptr) {
    const auto send_peer_json =
        [](const std::string& url, const std::string& path,
           const nlohmann::json& body) -> nlohmann::json {
      const auto target = ParseControllerEndpointTarget(url);
      const auto response = SendControllerHttpRequest(
          target, "POST", path, body.dump(),
          {{"Content-Type", "application/json"}}, 3000);
      return nlohmann::json::parse(response.body);
    };
    pre_auth_handlers.push_back(
        std::make_unique<DelegationLeaderRouteHandler>(
            network_leader_state.get(), gossip_service.get(),
            network_snapshot_source.get(), gossip_controller_url,
            send_peer_json,
            [connector_service]() {
              return connector_service->delegation().tasks().Identity();
            },
            [connector_service](const nlohmann::json& approval) {
              connector_service->delegation().tasks().Approve(approval);
            },
            pairing_policy_config));
    auto pairing = std::make_shared<LeaderPairing>(
        send_peer_json,
        [connector_service]() {
          return connector_service->delegation().tasks().Identity();
        },
        gossip_controller_url);
    pairing->leader_endpoint = [
        leader = network_leader_state.get(), gossip = gossip_service.get()]()
        -> std::optional<std::string> {
      const auto name = leader->CurrentLeader();
      if (!name)
        return std::nullopt;
      const auto view = gossip->View();
      const auto found = view.find(*name);
      if (found == view.end() || found->second.controller_url.empty())
        return std::nullopt;
      return found->second.controller_url;
    };
    // Runtime kill switch: the controller settings table can disable the
    // pairing consumer without a code rollback (see the rollout plan).
    // Absent or any value other than "false" = enabled.
    const auto pairing_setting =
        network_leader_store.LoadControllerSetting(kLeaderPairingSettingKey);
    if (pairing_setting.has_value() && *pairing_setting == "false") {
      std::cerr << "delegation leader_pairing disabled by setting "
                << kLeaderPairingSettingKey << "\n";
    } else if (!policy_config.l2_enabled ||
               !policy_config.delegation_enabled) {
      // The L2 policy is off (controller_policy.v1: selection.l2_enabled /
      // selection.delegation_enabled default to false): dynamic routing
      // stays disabled and every consumer keeps the local behavior.
      std::cerr << "delegation leader_pairing disabled: the L2 selection "
                   "policy is off (controller_policy.v1 selection.l2_enabled"
                   " / delegation_enabled)\n";
    } else {
      // shared_ptr: the resolver is stored in a std::function, whose target
      // must stay copy-constructible.
      connector_service->delegation().tasks().SetLeaderPairingResolver(
          [pairing](const nlohmann::json& task) {
            return pairing->PairForTask(task);
          });
    }
    // The controller's own per-node load report names its GOSSIP identity,
    // so the snapshot source (which keys peers by that name) can prefer the
    // validated reports.
    connector_service->delegation().SetSelfReportNodeName(
        gossip_controller_name);
    // The delegation capabilities derive available_slots from the shared
    // policy threshold (single source, selection plan task 11).
    connector_service->delegation().SetOverloadThreshold(
        policy_config.overload_threshold);
    // The plane-derived local executors: the catalog of this controller's
    // own planes merges into the advertised capabilities without any manual
    // profile. Runtime kill switch (same pattern as leader pairing):
    // absent or any value other than "false" = enabled.
    const auto plane_executors_setting =
        network_leader_store.LoadControllerSetting(kPlaneExecutorsSettingKey);
    if (plane_executors_setting.has_value() &&
        *plane_executors_setting == "false") {
      std::cerr << "delegation plane_executors disabled by setting "
                << kPlaneExecutorsSettingKey << "\n";
    } else {
      connector_service->delegation().SetPlaneExecutorPolicy(
          plane_executors_policy);
      connector_service->delegation().SetPlaneExecutorsEnabled(true);
    }
  }
  pre_auth_handlers.push_back(
      std::make_unique<GossipHttpRouteHandler>(gossip_service.get()));

  std::vector<std::unique_ptr<IControllerHttpRouteHandler>> post_auth_handlers;

  post_auth_handlers.push_back(std::make_unique<BundleHttpRouteHandler>(bundle_http_service));
  post_auth_handlers.push_back(
      std::make_unique<ModelLibraryHttpRouteHandler>(model_library_http_service));
  post_auth_handlers.push_back(
      std::make_unique<TrainingHttpRouteHandler>(training_service, settings));
  post_auth_handlers.push_back(
      std::make_unique<KnowledgeVaultHttpRouteHandler>(knowledge_vault_http_service));
  post_auth_handlers.push_back(std::make_unique<PlaneHttpRouteHandler>(plane_http_service));
  post_auth_handlers.push_back(
      std::make_unique<SkillsFactoryHttpRouteHandler>(skills_factory_http_service));
  post_auth_handlers.push_back(std::make_unique<ReadModelHttpRouteHandler>(read_model_http_service));
  post_auth_handlers.push_back(std::make_unique<CampusHttpService>(settings.control.node_names));
  post_auth_handlers.push_back(std::make_unique<SchedulerHttpRouteHandler>(scheduler_http_service));

  const ControllerListenerPolicy listener_policy(
      settings.control.compose.controller_internal_host);
  const bool webgateway_routes_enabled =
      listener_policy.WebGatewayRoutesEnabledForListener(listen_host);

  ControllerHttpRouter router(
      db_path,
      artifacts_root,
      webgateway_routes_enabled,
      auth_support,
      interaction_http_service,
      controller_health_service,
      std::move(pre_auth_handlers),
      std::move(post_auth_handlers),
      settings,
      {
          [&](int status_code,
              const json& payload,
              const std::map<std::string, std::string>& headers) {
            return naim::controller::HttpMessageSupport::BuildJsonResponse(status_code, payload, headers);
          },
          [&](const std::string& action_db_path, int assignment_id) {
            return assignment_orchestration_service.ExecuteRetryHostAssignmentAction(
                action_db_path,
                assignment_id);
          },
      });

  if (connector_service != nullptr) {
    connector_service->SetLocalRequest(
        [&router](const HttpRequest &request) { return router.HandleRequest(request); });
  }
  // Stop task workers before the router and the services captured by its
  // callback leave scope, including an exceptional server shutdown.
  const std::unique_ptr<ControllerConnectorService,
                        std::function<void(ControllerConnectorService *)>> task_shutdown(
      connector_service, [](ControllerConnectorService *service) {
        if (service != nullptr)
          service->Shutdown();
      });
  ControllerHttpServer server({
      [&](const HttpRequest& request) {
        const ControllerRequestContext::Scope scoped_request(request);
        return router.HandleRequest(request);
      },
      [&](SocketHandle client_fd,
         const std::string& interaction_db_path,
         const HttpRequest& request) {
        interaction_http_service.StreamPlaneInteractionSse(
            client_fd,
            interaction_db_path,
            request,
            auth_support);
      },
      [&](const naim::EventRecord& event) {
        return read_model_service.BuildEventPayloadItem(event);
      },
      []() {},
      [&](const HttpRequest& request) {
        return router.AuthorizeOperatorStream(request);
      },
      [&](SocketHandle client_fd, const std::string&, const HttpRequest& request) {
        router.StreamPlaneOffice(client_fd, request);
      },
  }, telemetry);

  ControllerKnowledgeMaintenanceService knowledge_maintenance(
      db_path,
      [db_path, &settings]() {
        const auto response =
            KnowledgeVaultService(settings.control).RecalculationUsageIndexs(db_path).AsAnswer();
        if (response.status_code >= 400) {
          throw std::runtime_error(
              "usage-index recalculation returned HTTP " +
              std::to_string(response.status_code));
        }
        // A low reserve must never authorize removal of live knowledge.
        const auto report = json::parse(response.body);
        if (report.contains("available_size") && report.contains("recommended_size_reserve") &&
            report.at("available_size") < report.at("recommended_size_reserve")) {
          std::cerr << "knowledge vault below reserve: available_bytes="
                    << report.at("available_size") << " reserve_bytes="
                    << report.at("recommended_size_reserve") << '\n';
        }
      },
      ControllerKnowledgeMaintenanceService::Schedule{});
  const bool maintenance_owner = knowledge_maintenance.Start();
  std::cout << "controller_knowledge_maintenance="
            << (maintenance_owner ? "owner" : "follower") << '\n';

  // The streams of the first requests start with the stored history.
  telemetry.Configure(db_path, settings.control.telemetry);
  const auto serve_result = server.Serve({
      db_path,
      artifacts_root,
      listen_host,
      listen_port,
      listener_policy.AdditionalListenHosts(listen_host, internal_listen_host),
      start_training_worker,
  }, std::move(stop));
  // The leader pairing resolver captured scope-local leader/gossip pointers:
  // drop it once serving stops so it can never dangle afterwards.
  if (connector_service != nullptr)
    connector_service->delegation().tasks().SetLeaderPairingResolver(nullptr);
  return serve_result;
}

}  // namespace naim::controller::serve_support
