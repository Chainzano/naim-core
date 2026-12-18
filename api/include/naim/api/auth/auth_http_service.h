#pragma once

#include <map>
#include <optional>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_http_support.h"
#include "naim/control/auth/auth_pending_flows.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

class AuthHttpService {
public:
  explicit AuthHttpService(AuthHttpSupport support);

  std::optional<HttpResponse> HandleRequest(const std::string &db_path,
                                            const HttpRequest &request) const;

private:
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
                                  const HttpRequest &request) const;
  HttpResponse HandleRegisterBegin(const std::string &db_path,
                                   const HttpRequest &request) const;
  HttpResponse HandleRegisterFinish(const std::string &db_path,
                                    const HttpRequest &request) const;
  HttpResponse HandleInvites(const std::string &db_path,
                             const HttpRequest &request) const;
  HttpResponse HandleInviteDelete(const std::string &db_path,
                                  const HttpRequest &request) const;
  HttpResponse HandleSshKeys(const std::string &db_path,
                             const HttpRequest &request) const;
  HttpResponse HandleSshKeyDelete(const std::string &db_path,
                                  const HttpRequest &request) const;
  HttpResponse HandleUserStorage(const std::string &db_path,
                                 const HttpRequest &request) const;
  HttpResponse HandleUserStorageItem(const std::string &db_path,
                                     const HttpRequest &request,
                                     const std::string &user_id) const;
  HttpResponse HandleUserStorageAuthLog(const std::string &db_path,
                                        const HttpRequest &request) const;
  HttpResponse HandleSshChallenge(const std::string &db_path,
                                  const HttpRequest &request) const;
  HttpResponse HandleSshVerify(const std::string &db_path,
                               const HttpRequest &request) const;
  HttpResponse HandleServiceAccounts(const std::string &db_path,
                                     const HttpRequest &request) const;
  HttpResponse HandleServiceAccountItem(const std::string &db_path,
                                        const HttpRequest &request,
                                        const std::string &account_path) const;
  HttpResponse HandleInstallationGrants(const std::string &db_path,
                                        const HttpRequest &request) const;
  HttpResponse HandleInstallationGrantExchange(
      const std::string &db_path, const HttpRequest &request) const;
  HttpResponse HandleInstallationGrantAudit(
      const std::string &db_path, const HttpRequest &request) const;
  HttpResponse HandleInstallationGrantItem(
      const std::string &db_path, const HttpRequest &request,
      const std::string &grant_path) const;

  AuthHttpSupport support_;
};
