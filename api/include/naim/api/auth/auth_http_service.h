#pragma once

#include <expected>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_http_support.h"
#include "naim/api/http/routed_request.h"
#include "naim/control/auth/audit_actor.h"
#include "naim/control/auth/sign_in_caller.h"
#include "naim/control/infra/service_result.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

class AuthHttpService {
public:
  explicit AuthHttpService(AuthHttpSupport support);

  std::optional<HttpResponse> HandleRequest(const std::string &db_path,
                                            const naim::controller::RoutedRequest &request) const;

private:
  using Action = HttpResponse (AuthHttpService::*)(const std::string &db_path,
                                                   const HttpRequest &request) const;
  // An action with the first argument of the path, for example an id.
  using ItemAction = HttpResponse (AuthHttpService::*)(const std::string &db_path,
                                                       const HttpRequest &request,
                                                       const std::string &argument) const;

  HttpResponse HandleState(const std::string &db_path,
                           const HttpRequest &request) const;
  HttpResponse HandleMe(const std::string &db_path,
                        const HttpRequest &request) const;
  HttpResponse HandleServiceAccountStatus(const std::string &db_path,
                                          const HttpRequest &request) const;
  HttpResponse HandleLogout(const std::string &db_path,
                            const HttpRequest &request) const;
  HttpResponse HandleBootstrapBegin(const std::string &db_path,
                                    const HttpRequest &request) const;
  HttpResponse HandleBootstrapFinish(const std::string &db_path,
                                     const HttpRequest &request) const;
  HttpResponse HandleLoginBegin(const std::string &db_path,
                                const HttpRequest &request) const;
  HttpResponse HandleLoginFinish(const std::string &db_path,
                                 const HttpRequest &request) const;
  HttpResponse HandleInviteLookup(const std::string &db_path,
                                  const HttpRequest &request,
                                  const std::string &token) const;
  HttpResponse HandleRegisterBegin(const std::string &db_path,
                                   const HttpRequest &request) const;
  HttpResponse HandleRegisterFinish(const std::string &db_path,
                                    const HttpRequest &request) const;
  HttpResponse HandleInvites(const std::string &db_path,
                             const HttpRequest &request) const;
  HttpResponse HandleInviteDelete(const std::string &db_path,
                                  const HttpRequest &request,
                                  const std::string &invite_id_text) const;
  HttpResponse HandleSshKeys(const std::string &db_path,
                             const HttpRequest &request) const;
  HttpResponse HandleSshKeyDelete(const std::string &db_path,
                                  const HttpRequest &request,
                                  const std::string &ssh_key_id_text) const;
  HttpResponse HandleUserStorage(const std::string &db_path,
                                 const HttpRequest &request) const;
  HttpResponse HandleUserStorageItem(const std::string &db_path,
                                     const HttpRequest &request,
                                     const std::string &user_id) const;
  HttpResponse HandleUserStorageAuthLog(const std::string &db_path,
                                        const HttpRequest &request) const;
  HttpResponse RefuseWithoutAdministrator() const;
  naim::controller::SignInCaller PlaneSignInCaller(const HttpRequest &request) const;
  HttpResponse HandleSshChallenge(const std::string &db_path,
                                  const HttpRequest &request) const;
  HttpResponse HandleSshVerify(const std::string &db_path,
                               const HttpRequest &request) const;
  HttpResponse HandleServiceAccounts(const std::string &db_path,
                                     const HttpRequest &request) const;
  HttpResponse HandleServiceAccountRotate(const std::string &db_path,
                                          const HttpRequest &request,
                                          const std::string &id) const;
  HttpResponse HandleServiceAccountRevoke(const std::string &db_path,
                                          const HttpRequest &request,
                                          const std::string &id) const;
  // `done_headers` are for a result without a refusal.
  HttpResponse Answer(const naim::controller::ServiceResult &result,
                      const std::map<std::string, std::string> &done_headers = {}) const;
  // Who changes the access key, or the answer when the caller cannot do it.
  std::expected<naim::controller::AuditActor, HttpResponse>
  AuthorizeServiceAccountChange(naim::ControllerStore &store,
                                const HttpRequest &request,
                                const std::string &id) const;
  // The installer of a node has no user.
  naim::controller::AuditActor Installer(const HttpRequest &request) const;
  HttpResponse HandleInstallationGrants(const std::string &db_path,
                                        const HttpRequest &request) const;
  HttpResponse HandleInstallationGrantExchange(
      const std::string &db_path, const HttpRequest &request) const;
  HttpResponse HandleInstallationGrantAudit(
      const std::string &db_path, const HttpRequest &request) const;
  HttpResponse HandleInstallationGrantAck(const std::string &db_path,
                                          const HttpRequest &request,
                                          const std::string &id) const;
  HttpResponse HandleInstallationGrantRevoke(const std::string &db_path,
                                             const HttpRequest &request,
                                             const std::string &id) const;

  AuthHttpSupport support_;
};

}  // namespace naim::controller
