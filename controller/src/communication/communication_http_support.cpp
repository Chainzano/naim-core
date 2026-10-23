#include "communication/communication_http_support.h"
#include "telemetry/telemetry_live_store.h"

CommunicationHttpSupport::CommunicationHttpSupport() {

}

naim::HostTotalTelemetryFrame
CommunicationHttpSupport::BuildTotalWorkload() const {
  return naim::controller::TelemetryLiveStore::Instance().BuildTotalWorkload();
}


std::optional<naim::UserRecord>
CommunicationHttpSupport::PrepareUserToMove(const std::string& db_path,
                                            const std::string& username) const {

  naim::ControllerStore store(db_path);
  store.Initialize();

  return store.LoadUserByUsername(username);
}

void CommunicationHttpSupport::ShareUser(const std::string &db_path,
                                         const std::string &username) const {

}
