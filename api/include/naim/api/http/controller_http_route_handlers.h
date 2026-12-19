#pragma once

#include <optional>
#include <string>

#include "naim/api/auth/auth_http_service.h"
#include "naim/api/bundle/bundle_http_service.h"
#include "naim/api/communication/communication_http_service.h"
#include "naim/api/delegation/controller_connector_service.h"
#include "naim/api/host/hostd_http_service.h"
#include "naim/api/http/controller_http_route_handler.h"
#include "naim/api/knowledge/knowledge_vault_http_service.h"
#include "naim/api/maglev/maglev_device_http_service.h"
#include "naim/api/model/model_library_http_service.h"
#include "naim/api/plane/plane_http_service.h"
#include "naim/api/read_model/read_model_http_service.h"
#include "naim/api/scheduler/scheduler_http_service.h"
#include "naim/api/skills/skills_factory_http_service.h"
#include "naim/control/training/training_service.h"

namespace naim::controller {

class AuthHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit AuthHttpRouteHandler(AuthHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  AuthHttpService& service_;

};

class HostdHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit HostdHttpRouteHandler(HostdHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  HostdHttpService& service_;
};

class BundleHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit BundleHttpRouteHandler(BundleHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  BundleHttpService& service_;
};

class ModelLibraryHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit ModelLibraryHttpRouteHandler(ModelLibraryHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  ModelLibraryHttpService& service_;
};

class TrainingHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit TrainingHttpRouteHandler(TrainingService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  TrainingService& service_;
};

class KnowledgeVaultHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit KnowledgeVaultHttpRouteHandler(KnowledgeVaultHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  KnowledgeVaultHttpService& service_;
};

class PlaneHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit PlaneHttpRouteHandler(PlaneHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  PlaneHttpService& service_;
};

class SkillsFactoryHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit SkillsFactoryHttpRouteHandler(SkillsFactoryHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  SkillsFactoryHttpService& service_;
};

class ReadModelHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit ReadModelHttpRouteHandler(ReadModelHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  ReadModelHttpService& service_;
};

class SchedulerHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit SchedulerHttpRouteHandler(SchedulerHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  SchedulerHttpService& service_;
};

class MaglevDeviceHttpRouteHandler final : public IControllerHttpRouteHandler {
 public:
  explicit MaglevDeviceHttpRouteHandler(MaglevDeviceHttpService& service);
  std::optional<HttpResponse> TryHandle(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const override;

 private:
  MaglevDeviceHttpService& service_;
};

class CommunicationServiceHandler final : public IControllerHttpRouteHandler {
public:
  explicit CommunicationServiceHandler(CommunicationHttpService& service);
  std::optional<HttpResponse> TryHandle(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const RoutedRequest& request) const override;


private:
  CommunicationHttpService& service_;
};

class CommunicationServiceHandlerPreAuth final : public IControllerHttpRouteHandler {
public:
  explicit CommunicationServiceHandlerPreAuth(CommunicationHttpService& service);
  std::optional<HttpResponse> TryHandle(
    const std::string& db_path,
    const std::string& default_artifacts_root,
    const RoutedRequest& request) const override;


private:
  CommunicationHttpService& service_;
};

}  // namespace naim::controller
