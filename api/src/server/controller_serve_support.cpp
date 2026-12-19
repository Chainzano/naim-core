#include "naim/api/server/controller_serve_support.h"
#include "naim/api/campus/campus_http_service.h"
#include "naim/api/training/training_controller_http.h"
#include "naim/control/campus/campus_plane_office_client.h"
#include "naim/control/campus/campus_rollout_service.h"
#include "naim/control/notifications/email_service.h"
#include <thread>
#include <chrono>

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
      },
      [db_path, &settings]() {
        const auto response =
            KnowledgeVaultService(settings.control).CleanUnusageData(db_path).AsAnswer();
        if (response.status_code >= 400) {
          throw std::runtime_error(
              "unused-data cleanup returned HTTP " +
              std::to_string(response.status_code));
        }
      },
      ControllerKnowledgeMaintenanceService::Schedule{});
  const bool maintenance_owner = knowledge_maintenance.Start();
  std::cout << "controller_knowledge_maintenance="
            << (maintenance_owner ? "owner" : "follower") << '\n';

  // The streams of the first requests start with the stored history.
  telemetry.Configure(db_path, settings.control.telemetry);
  return server.Serve({
      db_path,
      artifacts_root,
      listen_host,
      listen_port,
      listener_policy.AdditionalListenHosts(listen_host, internal_listen_host),
      start_training_worker,
  }, std::move(stop));
}

int ServeSkillsFactoryHttp(
    const std::string& db_path,
    const std::string& artifacts_root,
    const std::string& listen_host,
    int listen_port,
    SkillsFactoryHttpService& skills_factory_http_service,
    std::stop_token stop) {
  // This server has no telemetry streams.
  TelemetryLiveStore telemetry;
  ControllerHttpServer server({
      [&](const HttpRequest& request) {
        const ControllerRequestContext::Scope scoped_request(request);
        static const RouteList<bool> health{{"health.check", true}, {"system.status", true}};
        const RoutedRequest routed(request);
        if (health.HasPath(routed)) {
          return naim::controller::HttpMessageSupport::BuildJsonResponse(
              200,
              json{{"service", "naim-skills-factory"}, {"status", "ok"}},
              {});
        }
        if (const auto response =
                skills_factory_http_service.HandleRequest(db_path, artifacts_root, routed);
            response.has_value()) {
          return *response;
        }
        return naim::controller::HttpMessageSupport::BuildJsonResponse(404, json{{"status", "not_found"}}, {});
      },
      {},      // no chat streams
      [](const naim::EventRecord&) { return json::object(); },
      [](){},  // connector service pull is not required
      {},      // no operator event streams
  }, telemetry);

  return server.Serve({
      db_path,
      artifacts_root,
      listen_host,
      listen_port,
  }, std::move(stop));
}

}  // namespace naim::controller::serve_support
