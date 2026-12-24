#pragma once

#include <algorithm>
#include <charconv>
#include <chrono>
#include <memory>
#include <stdexcept>

#include "naim/api/http/controller_http_route_handler.h"
#include "naim/api/http/route_list.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/planning/controller_gossip.h"

namespace naim::controller {

// Planning uses only the administrator's seed names and approved endpoints.
// It does not import identities or transitively trust another controller's view.
class PlanningChannel {
 public:
  using Json = nlohmann::json;
  PlanningChannel(TaskDelegation& tasks, naim::GossipView seeds, std::string self)
      : tasks_(tasks), seeds_(std::move(seeds)), self_(std::move(self)) {}

  static bool ValidEndpoint(const std::string& url) {
    if (!url.starts_with("http://") || url.size() > 512) return false;
    const auto host = std::string_view(url).substr(7);
    const auto colon = host.find(':');
    const auto name = host.substr(0, colon);
    if (name.empty() || name.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_") !=
            std::string_view::npos) return false;
    if (colon == std::string_view::npos) return true;
    const auto port = host.substr(colon + 1);
    unsigned value = 0;
    const auto parsed = std::from_chars(port.data(), port.data() + port.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == port.data() + port.size() &&
           value > 0 && value <= 65535;
  }

  std::string Name(const std::string& url) const {
    if (!ValidEndpoint(url)) throw std::invalid_argument("Invalid planning endpoint");
    std::string name;
    for (const auto& [key, state] : seeds_) {
      if (state.controller_url != url) continue;
      if (!name.empty() || key == self_) throw std::invalid_argument("Ambiguous planning peer");
      name = key;
    }
    if (name.empty()) throw std::invalid_argument("Unknown planning endpoint");
    return name;
  }

  Json Send(const std::string& url, const std::string& path, const Json& body) const {
    const auto name = Name(url);
    const auto approved = tasks_.PlanningPeer(url);
    const auto fingerprint = approved.at("identity").at("fingerprint").get<std::string>();
    const bool gossip = path == "/api/v1/gossip/exchange";
    const auto envelope = tasks_.Seal(fingerprint,
        {{"planning_route", path}, {"body", gossip ? OwnEntry(body, self_) : body}});
    ControllerHttpBufferPolicy policy;
    policy.max_response_bytes = 6 * 1024 * 1024;
    const auto response = SendControllerHttpRequest(
        ParseControllerEndpointTarget(url), "POST", path, envelope.dump(),
        {{"Content-Type", "application/json"}}, gossip ? 2000 : 3000, policy);
    if (response.status_code != 200) throw std::runtime_error("Planning request declined");
    const auto reply = Json::parse(response.body);
    if (reply.at("from") != fingerprint) throw std::runtime_error("Unexpected controller");
    const auto opened = tasks_.OpenPlanningMessage(reply, path, envelope.at("nonce"));
    const auto& result = opened.at("payload").at("body");
    if (gossip) return PeerEntry(result, name, url);
    if (path == "/api/v1/leader/pair" &&
        (result.at("identity") != approved.at("identity") || result.at("endpoint") != url))
      throw std::runtime_error("Unexpected pairing identity");
    if (path == "/api/v1/leader/target" &&
        result.at("controller_name") != Name(result.at("endpoint")))
      throw std::runtime_error("Unexpected delegation endpoint");
    return result;
  }

  Json OpenRequest(const Json& envelope, const std::string& path) const {
    const auto opened = tasks_.OpenPlanningMessage(envelope, path);
    const auto& peer = opened.at("peer");
    const auto url = peer.at("endpoint").get<std::string>();
    const auto name = Name(url);
    const auto& body = opened.at("payload").at("body");
    if (path == "/api/v1/gossip/exchange") return PeerEntry(body, name, url);
    if (path == "/api/v1/leader/confirm") {
      if (body.at("controller_name") != name) throw std::runtime_error("Wrong target");
    } else {
      const auto& requester = body.at("requester");
      if (requester.at("identity") != peer.at("identity") || requester.at("endpoint") != url)
        throw std::runtime_error("Wrong requester");
    }
    return body;
  }

  Json Reply(const Json& request, const std::string& path, const Json& body) const {
    return tasks_.Seal(request.at("from"),
        {{"planning_route", path}, {"body", path == "/api/v1/gossip/exchange"
                                                 ? OwnEntry(body, self_) : body}},
        request.at("nonce"));
  }

 private:
  static Json OwnEntry(const Json& body, const std::string& name) {
    const auto view = naim::ParseGossipView(body);
    if (!view || !view->contains(name)) throw std::runtime_error("Missing controller report");
    return naim::SerializeGossipView({{name, view->at(name)}});
  }

  static Json PeerEntry(const Json& body, const std::string& name, const std::string& url) {
    const auto view = naim::ParseGossipView(body);
    if (!view || view->size() != 1 || !view->contains(name) ||
        view->at(name).controller_url != url) throw std::runtime_error("Wrong controller report");
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const auto observed = view->at(name).load.observed_at_ms;
    if (observed > now + 30000 || observed <= 0) throw std::runtime_error("Invalid report time");
    // Reject implausible counters before they can advance the shared clock.
    if (view->at(name).version > static_cast<std::uint64_t>(now))
      throw std::runtime_error("Invalid report version");
    return naim::SerializeGossipView(*view);
  }

  TaskDelegation& tasks_;
  naim::GossipView seeds_;
  std::string self_;
};

class PlanningRoutes final : public IControllerHttpRouteHandler {
 public:
  PlanningRoutes(std::shared_ptr<PlanningChannel> channel,
                 std::unique_ptr<IControllerHttpRouteHandler> gossip,
                 std::unique_ptr<IControllerHttpRouteHandler> leader)
      : channel_(std::move(channel)), gossip_(std::move(gossip)), leader_(std::move(leader)) {}

  std::optional<HttpResponse> TryHandle(const std::string& db, const std::string& root,
                                        const RoutedRequest& routed) const override {
    static const RouteList<bool> routes{{"peer.gossip", true}, {"peer.leader.confirm", false},
        {"peer.leader.target", false}, {"peer.leader.pair", false}, {"leader.state", false}};
    const auto* gossip = routes.FindPath(routed);
    if (!gossip) return std::nullopt;
    const auto& request = routed.http();
    const HttpResponse denied{403, "application/json", R"({"error":"planning_denied"})", {}};
    if (!channel_ || !routed.route()) return denied;
    if (request.method == "GET") {
      if (request.remote_address != "127.0.0.1" && request.remote_address != "::1") return denied;
      return leader_->TryHandle(db, root, routed);
    }
    if (request.body.size() > 6 * 1024 * 1024) return denied;
    try {
      const auto envelope = nlohmann::json::parse(request.body);
      auto decoded = request;
      decoded.body = channel_->OpenRequest(envelope, request.path).dump();
      auto response = (*gossip ? gossip_ : leader_)->TryHandle(db, root, RoutedRequest(decoded));
      if (!response || response->status_code != 200) return denied;
      response->body = channel_->Reply(envelope, request.path,
                                       nlohmann::json::parse(response->body)).dump();
      return response;
    } catch (const std::exception&) {
      return denied;
    }
  }

 private:
  std::shared_ptr<PlanningChannel> channel_;
  std::unique_ptr<IControllerHttpRouteHandler> gossip_;
  std::unique_ptr<IControllerHttpRouteHandler> leader_;
};

}  // namespace naim::controller
