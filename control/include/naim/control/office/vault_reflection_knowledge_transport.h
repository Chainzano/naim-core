#pragma once

#include "naim/control/office/plane_reflection_knowledge_transport.h"
#include "naim/control/settings/control_settings.h"

namespace naim::controller {

// The office reflection requests through KnowledgeVaultService, to the
// Knowledge Vault service of the plane (`knowledge.service_id`).
class VaultReflectionKnowledgeTransport final : public PlaneReflectionKnowledgeTransport {
 public:
  explicit VaultReflectionKnowledgeTransport(const ControlSettings& settings)
      : settings_(settings) {}

  HttpResponse Send(const std::string& db_path, const naim::DesiredState& state,
                    const std::string& method, const std::string& path,
                    const nlohmann::json& body,
                    const std::map<std::string, std::string>& query) const override;

  static constexpr int kTimeoutMs = 30000;

 private:
  const ControlSettings& settings_;
};

}  // namespace naim::controller
