#include "naim/connector/connector_relay.h"
#include "naim/http/peer_controller_client.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <chrono>
#include <stdexcept>

namespace naim::connector_server {
namespace {
using Json = nlohmann::json;
constexpr auto Protocol = "naim-task-delegation-v1";
void Check(const Json &envelope, const Json &sender) {
  if (!envelope.is_object() || envelope.size() != 6 ||
      envelope.dump().size() > 6 * 1024 * 1024 ||
      envelope.at("protocol") != Protocol ||
      naim::DecodeBytesBase64(envelope.at("nonce")).size() != 24)
    throw std::invalid_argument("Use a bounded signed task envelope.");
  auto signed_message = envelope;
  signed_message.erase("signature");
  if (!naim::VerifyDetachedBase64(signed_message.dump(),
                                  envelope.at("signature"),
                                  sender.at("public_key_base64")))
    throw std::invalid_argument("The relay sender signature is invalid.");
}
} // namespace

ConnectorRelay::ConnectorRelay(const Json &routes, const std::string &database,
                               int history_limit, Transport transport)
    : routes_(Json::object()),
      store_(database, std::clamp(history_limit, 1, 1024)),
      transport_(transport ? std::move(transport)
                           : Transport([](const std::string &endpoint,
                                          const Json &envelope) {
                               return controller::PeerControllerClient::Send(
                                   endpoint, controller::PeerControllerClient::kDelegationPath,
                                   envelope, 2000);
                             })) {
  if (!routes.is_array() || routes.size() > 128)
    throw std::invalid_argument("Install at most 128 approved relay routes.");
  for (const auto &route : routes) {
    const auto key = route.at("public_key_base64").get<std::string>();
    const auto fingerprint = naim::ComputeKeyFingerprintHex(key);
    if (naim::DecodeBytesBase64(key).size() != 32 ||
        route.at("fingerprint") != fingerprint || routes_.contains(fingerprint))
      throw std::invalid_argument("Install distinct verified relay node keys.");
    routes_[fingerprint] = {{"public_key_base64", key},
                            {"endpoint", controller::PeerControllerClient::Endpoint(
                                             route.at("endpoint"))}};
  }
  store_.Initialize();
}

ConnectorRelay::Json ConnectorRelay::Forward(const Json &envelope) {
  const auto from = envelope.at("from").get<std::string>();
  const auto to = envelope.at("to").get<std::string>();
  if (from == to || !routes_.contains(from) || !routes_.contains(to))
    throw std::invalid_argument("Both task relay nodes must be approved.");
  Check(envelope, routes_.at(from));
  {
    std::lock_guard lock(mutex_);
    const auto second = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    auto &[window, count] = rates_[from];
    if (window != second) {
      window = second;
      count = 0;
    }
    if (++count > 128)
      throw std::invalid_argument("The task relay sender rate is exceeded.");
  }
  const auto response = transport_(routes_.at(to).at("endpoint"), envelope);
  if (response.at("from") != to || response.at("to") != from)
    throw std::invalid_argument(
        "The relay response has the wrong destination.");
  Check(response, routes_.at(to));
  {
    std::lock_guard lock(mutex_);
    ConnectorNodeRecord node;
    node.node_name = from;
    node.state = "approved";
    node.status_json = "{}";
    store_.UpsertNode(node);
    store_.AppendNodeStatus(from, 0, 0, Json{{"delivered_to", to}}.dump());
  }
  return response;
}
} // namespace naim::connector_server
