#include "app/controller_serve_support.h"
#include "notifications/email_service.h"
#include "training/training_controller_http.h"
#include <thread>
#include <chrono>

#include "app/controller_composition_support.h"
#include "app/controller_knowledge_maintenance_service.h"
#include "app/controller_listener_policy.h"
#include "app/controller_request_context.h"
#include "app/controller_route_summary_builder.h"
#include "infra/controller_network_manager.h"
#include "interaction/interaction_conversation_service.h"
#include "interaction/interaction_http_executor_factory.h"
#include "interaction/interaction_request_contract_support.h"
#include "interaction/interaction_request_identity_support.h"
#include "interaction/interaction_sse_frame_builder.h"

#include "app/controller_connector_service.h"
#include "communication/communication_http_service.h"

namespace naim::controller::serve_support {

using nlohmann::json;
using SocketHandle = naim::platform::SocketHandle;

namespace {

// Trust marker set by ControllerConnectorService on receive side.
// Pair-proxy requests are already authorized on the customer node;
// here we only allow them to run for staged foreign plans.
bool IsPairProxyRequest(const HttpRequest& request) {
  for (const auto& [key, value] : request.headers) {
    std::string lowered;
    lowered.reserve(key.size());
    for (unsigned char ch : key) {
      lowered.push_back(static_cast<char>(std::tolower(ch)));
    }
    if (lowered == "x-naim-pair-proxy" && value == "1") {
      return true;
    }
  }
  return false;
}

std::optional<std::string> PairProxyPlaneName(const HttpRequest& request) {
  constexpr std::string_view kPrefix = "/api/v1/planes/";
  if (request.path.rfind(std::string(kPrefix), 0) != 0) {
    return std::nullopt;
  }
  const std::string remainder = request.path.substr(kPrefix.size());
  const auto slash = remainder.find('/');
  if (slash == std::string::npos || slash == 0) {
    return std::nullopt;
  }
  return remainder.substr(0, slash);
}

}  // namespace

int ServeControllerHttp(
    const std::string &db_path, const std::string &artifacts_root,
    const std::string &listen_host, int listen_port,
    const std::optional<std::string> &internal_listen_host,
    const std::optional<std::filesystem::path> &ui_root,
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
    IAssignmentOrchestrationService &assignment_orchestration_service) {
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
  std::jthread email_worker([db_path](std::stop_token stop) {
    while (!stop.stop_requested()) {
      try { EmailService(db_path).Pump(); }
      catch (const std::exception&) { std::cerr << "Email notification worker unavailable\n"; }
      for (int step=0; step<20 && !stop.stop_requested(); ++step)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  });
  ControllerUiService controller_ui_service;
  ControllerHealthService controller_health_service;
  ProtocolRegistryService protocol_registry_service;
  MaglevDeviceHttpService maglev_device_http_service(auth_support);

  std::vector<std::unique_ptr<IControllerHttpRouteHandler>> pre_auth_handlers;
  pre_auth_handlers.push_back(std::make_unique<AuthHttpRouteHandler>(auth_http_service));
  pre_auth_handlers.push_back(std::make_unique<HostdHttpRouteHandler>(hostd_http_service));
  pre_auth_handlers.push_back(std::make_unique<TrainingControllerExchangeRouteHandler>());

#ifdef NAIM_FEATURE_DELEGATION
  pre_auth_handlers.push_back(std::make_unique<CommunicationServiceHandlerPreAuth>(
    *communication_service));
#endif  // NAIM_FEATURE_DELEGATION

  std::vector<std::unique_ptr<IControllerHttpRouteHandler>> post_auth_handlers;
#ifdef NAIM_FEATURE_DELEGATION
  post_auth_handlers.push_back(std::make_unique<CommunicationServiceHandler>(
    *communication_service));
#endif  // NAIM_FEATURE_DELEGATION

  post_auth_handlers.push_back(std::make_unique<BundleHttpRouteHandler>(bundle_http_service));
  post_auth_handlers.push_back(
      std::make_unique<ModelLibraryHttpRouteHandler>(model_library_http_service));
  post_auth_handlers.push_back(std::make_unique<TrainingHttpRouteHandler>(training_service));
  post_auth_handlers.push_back(
      std::make_unique<KnowledgeVaultHttpRouteHandler>(knowledge_vault_http_service));
  post_auth_handlers.push_back(std::make_unique<PlaneHttpRouteHandler>(plane_http_service));
  post_auth_handlers.push_back(
      std::make_unique<SkillsFactoryHttpRouteHandler>(skills_factory_http_service));
  post_auth_handlers.push_back(std::make_unique<ReadModelHttpRouteHandler>(read_model_http_service));
  post_auth_handlers.push_back(std::make_unique<SchedulerHttpRouteHandler>(scheduler_http_service));
  post_auth_handlers.push_back(
      std::make_unique<ProtocolRegistryHttpRouteHandler>(protocol_registry_service));
  post_auth_handlers.push_back(
      std::make_unique<MaglevDeviceHttpRouteHandler>(maglev_device_http_service));

  const ControllerListenerPolicy listener_policy;
  const bool webgateway_routes_enabled =
      listener_policy.WebGatewayRoutesEnabledForListener(listen_host);
  const ControllerRouteSummaryBuilder route_summary_builder;

  ControllerHttpRouter router(
      db_path,
      artifacts_root,
      ui_root,
      webgateway_routes_enabled,
      auth_support,
      interaction_http_service,
      controller_health_service,
      std::move(pre_auth_handlers),
      std::move(post_auth_handlers),
      {
          [&](int status_code,
              const json& payload,
              const std::map<std::string, std::string>& headers) {
            return composition_support::BuildJsonResponse(status_code, payload, headers);
          },
          [&](const std::filesystem::path& root, const std::string& request_path) {
            return controller_ui_service.ResolveRequestPath(root, request_path);
          },
          [&](const std::filesystem::path& file_path) {
            return controller_ui_service.BuildStaticFileResponse(file_path);
          },
          [&](const std::string& action_db_path, int assignment_id) {
            return assignment_orchestration_service.ExecuteRetryHostAssignmentAction(
                action_db_path,
                assignment_id);
          },
      });

#ifdef NAIM_FEATURE_DELEGATION
  // Wire receive-side executors: proxied JSON + SSE run through the same
  // local code as ordinary HTTP (router for JSON, preparation + segment
  // executors for streams). Connector only knows the signatures.
  if (connector_service != nullptr) {
    connector_service->SetInteractionProxyExecutor(
        [&router](const HttpRequest& proxy_request) { return router.HandleRequest(proxy_request); });
    // Local create executor for the create-plane interceptor: runs an
    // identical upsert through PlaneHttpService (same as HandlePlanesCollection
    // POST) so the local row exists before CreateDelegatedPlan stages the meta
    // on the pair node. Direct upsert path has no GPU/VRAM gate — those checks
    // happen only at request handling / start time.
    connector_service->SetLocalPlaneCreateExecutor(
        [&plane_http_service](const std::string& action_db_path,
                              const std::string& action_artifacts_root,
                              const HttpRequest& create_request) {
          auto local = create_request;
          local.headers["x-naim-pair-proxy"] = "1";
          const auto response = plane_http_service.HandleRequest(
              action_db_path, action_artifacts_root, local);
          if (response.has_value()) {
            return *response;
          }
          HttpResponse fallback;
          fallback.status_code = 500;
          fallback.content_type = "application/json";
          fallback.body = nlohmann::json{{"status", "error"},
                                         {"code", "local_create_failed"},
                                         {"message", "local plane upsert returned no response"}}
                              .dump();
          fallback.headers["Content-Type"] = fallback.content_type;
          return fallback;
        });
    connector_service->SetInteractionStreamExecutor(
        [&interaction_http_service, &auth_support, &db_path](
            const HttpRequest& proxy_request, const std::string& stream_request_id,
            ControllerConnectorService::InteractionStreamChunkFn on_chunk,
            ControllerConnectorService::InteractionStreamDoneFn on_done,
            std::shared_ptr<std::atomic<bool>> cancelled) {
          (void)interaction_http_service;
          // Same preparation path as the local SSE entry: resolve plane,
          // authenticate pair-proxy trust, validate, resolve context.
          const auto executor_factory =
              InteractionHttpExecutorFactory(interaction_http_service.support_for_proxy());
          const auto setup_result = executor_factory
                                        .MakeStreamRequestPreparationService(
                                            [&](const PlaneInteractionResolution& resolution,
                                                InteractionRequestContext* request_context) {
                                              return interaction_http_service
                                                  .ResolveRequestContext(resolution,
                                                                         request_context);
                                            })
                                        .Prepare(db_path, proxy_request, stream_request_id,
                                                 auth_support);
          if (setup_result.error_response.has_value()) {
            nlohmann::json payload = nlohmann::json::object();
            payload["status_code"] = setup_result.error_response->status_code;
            payload["body"] = setup_result.error_response->body;
            payload["stream_request_id"] = stream_request_id;
            (void)on_chunk("error", payload);
            (void)on_done();
            return true;
          }
          const std::string plane_name = setup_result.setup->plane_name;
          PlaneInteractionResolution resolution = std::move(setup_result.setup->resolution);
          InteractionRequestContext request_context =
              std::move(setup_result.setup->request_context);
          ResolvedInteractionPolicy resolved_policy =
              std::move(setup_result.setup->resolved_policy);
          const std::string stream_session_id =
              request_context.conversation_session_id.empty()
                  ? InteractionRequestIdentitySupport{}.GenerateSessionId()
                  : request_context.conversation_session_id;
          const auto stream_session_executor = executor_factory.MakeStreamSessionExecutor();
          const auto stream_segment_executor = executor_factory.MakeStreamSegmentExecutor();
          auto cancelled_flag = std::move(cancelled);
          const auto result = stream_session_executor.Execute(
              stream_request_id, stream_session_id, plane_name, resolution, request_context,
              resolved_policy,
              [&](const nlohmann::json& payload, int segment_index) {
                if (cancelled_flag && cancelled_flag->load()) {
                  return StreamedInteractionSegmentResult{};
                }
                return stream_segment_executor.Execute(
                    resolution, request_context, resolved_policy, stream_session_id,
                    stream_request_id, payload, segment_index,
                    [&](const std::string& model, const std::string& delta) {
                      if (cancelled_flag && cancelled_flag->load()) {
                        return false;
                      }
                      return on_chunk("delta", nlohmann::json{{"request_id", stream_request_id},
                                                              {"session_id", stream_session_id},
                                                              {"segment_index", segment_index},
                                                              {"continuation_index", segment_index},
                                                              {"model", model},
                                                              {"delta", delta}});
                    },
                    [&](const std::string& event_name, const nlohmann::json& frame) {
                      if (cancelled_flag && cancelled_flag->load()) {
                        return false;
                      }
                      return on_chunk(event_name, frame);
                    });
              },
              [&](const std::string& event_name, const nlohmann::json& frame) {
                if (cancelled_flag && cancelled_flag->load()) {
                  return false;
                }
                return on_chunk(event_name, frame);
              },
              [&]() {
                if (cancelled_flag && cancelled_flag->load()) {
                  return false;
                }
                return on_done();
              });
          (void)InteractionConversationService().PersistResponse(db_path, resolution,
                                                                 &request_context, result);
          return true;
        });
  }
#endif  // NAIM_FEATURE_DELEGATION
  ControllerHttpServer server({
      [&](const HttpRequest& request) {
        const ControllerRequestContext::Scope scoped_request(request);
        if (IsPairProxyRequest(request)) {
          if (const auto plane_name = PairProxyPlaneName(request)) {
            try {
              naim::ControllerStore store(db_path);
              store.Initialize();
              if (const auto plane = store.LoadPlane(*plane_name)) {
                if (!plane->delegated_from.empty()) {
                  return router.HandleRequest(request);
                }
              }
            } catch (...) {
            }
            return composition_support::BuildJsonResponse(
                502, json{{"status", "error"},
                          {"code", "delegated_not_local"},
                          {"message", "plan is not staged as delegated on this node"}},
                {});
          }
        }
        return router.HandleRequest(request);
      },
      [&](SocketHandle client_fd,
         const std::string& interaction_db_path,
         const HttpRequest& request) {
#ifdef NAIM_FEATURE_DELEGATION
        // Per-plane redirect through the connector: delegated plans stream
        // via ProxyStreamToSocket, local plans keep the untouched local path.
        if (connector_service != nullptr) {
          const auto plane_name =
              InteractionRequestContractSupport{}.ParseInteractionStreamPlaneName(
                  request.method, request.path);
          if (plane_name.has_value() && connector_service->IsDelegatedPlane(*plane_name)) {
            (void)connector_service->ProxyStreamToSocket(client_fd, *plane_name, request);
            return;
          }
        }
#endif  // NAIM_FEATURE_DELEGATION
        interaction_http_service.StreamPlaneInteractionSse(
            client_fd,
            interaction_db_path,
            request,
            auth_support);
      },
      [](const std::string& method, const std::string& path) {
        return InteractionRequestContractSupport{}.ParseInteractionStreamPlaneName(
            method, path);
      },
      [&](const naim::EventRecord& event) {
        return read_model_service.BuildEventPayloadItem(event);
      },
#ifdef NAIM_FEATURE_DELEGATION
       [&connector_service]() {
       if (connector_service != nullptr) {
         connector_service->pull();
       }
     }
#else
       []() {}
#endif  // NAIM_FEATURE_DELEGATION
  });

  ControllerKnowledgeMaintenanceService knowledge_maintenance(
      db_path,
      [db_path]() {
        const auto response = KnowledgeVaultService{}.RecalculationUsageIndexs(db_path);
        if (response.status_code >= 400) {
          throw std::runtime_error(
              "usage-index recalculation returned HTTP " +
              std::to_string(response.status_code));
        }
      },
      [db_path]() {
        const auto response = KnowledgeVaultService{}.CleanUnusageData(db_path);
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

  return server.Serve({
      db_path,
      artifacts_root,
      listen_host,
      listen_port,
      ui_root,
      route_summary_builder.BuildControllerRoutesSummary(
          webgateway_routes_enabled),
      true,
      listener_policy.AdditionalListenHosts(listen_host, internal_listen_host),
      start_training_worker,
  });
}

int ServeSkillsFactoryHttp(
    const std::string& db_path,
    const std::string& artifacts_root,
    const std::string& listen_host,
    int listen_port,
    SkillsFactoryHttpService& skills_factory_http_service) {
  ControllerHttpServer server({
      [&](const HttpRequest& request) {
        const ControllerRequestContext::Scope scoped_request(request);
        if (request.path == "/health" || request.path == "/api/v1/health") {
          return composition_support::BuildJsonResponse(
              200,
              json{{"service", "naim-skills-factory"}, {"status", "ok"}},
              {});
        }
        if (const auto response =
                skills_factory_http_service.HandleRequest(db_path, artifacts_root, request);
            response.has_value()) {
          return *response;
        }
        return composition_support::BuildJsonResponse(404, json{{"status", "not_found"}}, {});
      },
      [](SocketHandle client_fd, const std::string&, const HttpRequest&) {
        ControllerNetworkManager::ShutdownAndCloseSocket(client_fd);
      },
      [](const std::string&, const std::string&) -> std::optional<std::string> {
        return std::nullopt;
      },
      [](const naim::EventRecord&) { return json::object(); },

      [](){} // connector service pull is not required
  });

  return server.Serve({
      db_path,
      artifacts_root,
      listen_host,
      listen_port,
      std::nullopt,
      ControllerRouteSummaryBuilder{}.BuildSkillsFactoryRoutesSummary(),
  });
}

}  // namespace naim::controller::serve_support
