#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/api/host/hostd_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/host/host_registry_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class HostdHttpService {
 public:
  explicit HostdHttpService(HostdHttpSupport support);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const naim::controller::RoutedRequest& request) const;

 private:
  using Action = HttpResponse (HostdHttpService::*)(const std::string& db_path,
                                                    const HttpRequest& request) const;
  // An action that reads arguments of the path.
  using RoutedAction = HttpResponse (HostdHttpService::*)(
      const std::string& db_path, const naim::controller::RoutedRequest& routed) const;

  // Authenticates the node and decrypts the request. The answer has the result
  // of `operation(store, node_name, body)`.
  template <typename Operation>
  HttpResponse HandleNodeRequest(
      const std::string& db_path,
      const HttpRequest& request,
      const std::string& message_type,
      const Operation& operation) const;
  HttpResponse HandleRegister(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleHosts(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandlePeerLinks(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleFileTransferTickets(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleFileTransferTicketValidate(
      const std::string& db_path,
      const HttpRequest& request) const;
  // Issues a ticket for one NAIM release image of another host (peer image
  // transfer). The source checks it with the file ticket validation.
  HttpResponse HandleImageTransferTickets(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleTrainingUploadExchange(
      const std::string& db_path, const HttpRequest& request) const;
  HttpResponse HandleControllerCheckExchange(const std::string &db_path,
                                               const HttpRequest &request) const;
  HttpResponse HandleTrainingBudgetExchange(const std::string &db_path,
                                            const HttpRequest &request) const;
  HttpResponse HandleFileUploadTickets(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleFileUploadTicketValidate(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleHostRevoke(
      const std::string& db_path,
      const naim::controller::RoutedRequest& routed) const;
  HttpResponse HandleHostRotateKey(
      const std::string& db_path,
      const naim::controller::RoutedRequest& routed) const;
  HttpResponse HandleHostResetOnboarding(
      const std::string& db_path,
      const naim::controller::RoutedRequest& routed) const;
  HttpResponse HandleHostStorageRole(
      const std::string& db_path,
      const naim::controller::RoutedRequest& routed) const;
  HttpResponse HandleHostPool(
      const std::string& db_path,
      const naim::controller::RoutedRequest& routed) const;
  HttpResponse HandleSessionOpen(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleSessionHeartbeat(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleNextAssignment(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleAssignmentAction(
      const std::string& db_path,
      const naim::controller::RoutedRequest& routed) const;
  HttpResponse HandleModelArtifactChunkRequest(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleModelArtifactChunkPoll(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleModelArtifactManifestRequest(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleModelArtifactManifestPoll(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleObservations(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleTelemetry(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleEvents(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleDiskRuntimeState(
      const std::string& db_path,
      const HttpRequest& request) const;
  HttpResponse HandleDiskRuntimeStateLoad(
      const std::string& db_path,
      const HttpRequest& request) const;

  HostdHttpSupport support_;
};

}  // namespace naim::controller
