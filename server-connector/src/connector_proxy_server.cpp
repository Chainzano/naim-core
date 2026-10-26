
#include "connector_proxy_server.h"
#include <iostream>
#include <nlohmann/json.hpp>
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <memory>
// #include "session.h" // Assuming you have your Session class here

namespace naim {
namespace connector_server {

ConnectorProxyServer::ConnectorProxyServer(ConnectorRuntimeConfig config)
  : config_(std::move(config)),
  stop_requested_(false),
  connector_(this) {

  if (config_.listen_port == config_.listen_proxy_port) {
    throw std::runtime_error("The listen proxy port must not be same as listen port");
  }

  // Persistence is optional: an empty db_path yields a disabled store whose
  // operations are no-ops, preserving the original in-memory-only behaviour.
  store_ = std::make_unique<ConnectorStore>(config_.db_path,
                                            config_.status_history_limit);
  store_->Initialize();
}

int ConnectorProxyServer::Run() {

    try {
        // Parse IP address and port from the configuration
        boost::asio::ip::tcp::endpoint endpoint(
            boost::asio::ip::make_address(config_.listen_host),
            config_.listen_proxy_port
        );

        // Initialize the acceptor with the io_context
        acceptor_ = std::make_unique<boost::asio::ip::tcp::acceptor>(io_context_, endpoint);

        // Start the first asynchronous accept operation
        doAccept();

        // Block the current thread and process Asio events
        // This loop will run until io_context_.stop() is called
        io_context_.restart();

    } catch (const std::exception& e) {
        // Handle potential initialization or runtime exceptions
        // std::cerr << "ConnectorProxyServer error: " << e.what() << std::endl;
        return -1;
    }

    return 0;
}

void ConnectorProxyServer::Pull() {
  io_context_.poll();
}

void ConnectorProxyServer::RequestStop() {
    const bool was_requested = stop_requested_.exchange(true);

    if (!was_requested) {
        // Use boost::asio::post to safely interact with Asio objects
        // from a different thread (e.g., a signal handler thread)
        boost::asio::post(io_context_, [this]() {
            if (acceptor_ && acceptor_->is_open()) {
                boost::system::error_code ec;
                acceptor_->close(ec);
            }
            // Stop the io_context to unblock the Run() method
            io_context_.stop();
        });
    }
}

void ConnectorProxyServer::doAccept() {
    acceptor_->async_accept(
        [this](boost::system::error_code ec, boost::asio::ip::tcp::socket socket) {
            if (!ec) {
              auto session = std::make_shared<ConnectorSession>(std::move(socket),
                                                                std::bind(&ConnectorProxyServer::HandleMessage, this,
                                                                          std::placeholders::_1, std::placeholders::_2),
                                                                std::bind(&ConnectorProxyServer::HandleError, this,
                                                                          std::placeholders::_1, std::placeholders::_2));

              active_sessions.insert(session);
              session->Start();
            }

            // Continue listening for new connections unless stop was requested
            if (!stop_requested_.load()) {
                doAccept();
            }
        }
    );
}


void ConnectorProxyServer::HandleStatusUpdate(const std::string &node_name,
                                         const std::shared_ptr<ConnectorSession>& session,
                                         float load_status,
                                         int ping_ms,
                                         nlohmann::json payload) {

  if (node_name.empty()) {
    throw std::runtime_error("ConnectorProxyServer required node name");
  }

  if (!sessions_.contains(node_name)) {
    sessions_[node_name] = session;
    session->SetNodeName(node_name);
  } else {
    if (sessions_[node_name].lock() != session) {
      std::cout << "The node '" << node_name << "' session was changed" << std::endl;
      sessions_[node_name] = session;
    }
  }

  connector_.UpdateNode(NodeLocation(node_name, "", ping_ms, load_status));
  const auto new_pairs = connector_.RecalculatePairs();
  PersistNewPairs(new_pairs);
  PersistNodeStatus(node_name, ping_ms, load_status, payload);
}

bool ConnectorProxyServer::HasMetrics(const std::string &node_name) {
  return connector_.HasMetrics(node_name);
}

bool ConnectorProxyServer::PairEstablished(const std::string &node_name,
                                           const std::string &pair_node_name) const
{

  if (!sessions_.contains(pair_node_name)) {
    return false;
  }

  // Notify BOTH sides of the pair: the overloaded node (which will delegate)
  // and the free node (which will receive the delegated work). Each controller
  // only learns its pairing from a proxystatus push, so both must be told.
  if (sessions_.contains(node_name)) {
    if (auto session = sessions_.at(node_name).lock()) {
      SendStatus(node_name);
    }
  }

  if (auto session = sessions_.at(pair_node_name).lock()) {
    SendStatus(pair_node_name);
  }

  return true;
}

void ConnectorProxyServer::SendStatus(const std::string& node_name) const {
  // Check if weak_ptr to pair session is still valid
  const bool is_paired = connector_.HasPair(node_name);

  // Build JSON payload
  nlohmann::json payload = {
    {"type", "proxystatus"},
    {"has_pair", is_paired},

  };

  // The session may have been dropped between the caller's check and this
  // point (a concurrent disconnect). That is benign: the node is gone, so
  // there is no one to notify. Return instead of throwing, which would
  // otherwise unwind the io thread mid status-update.
  auto it = sessions_.find(node_name);
  if (it == sessions_.end()) {
    return;
  }
  if (auto session = it->second.lock()) {
    session->PlanToWrite(payload);
  }
}

void ConnectorProxyServer::PersistNewPairs(
    const std::vector<std::pair<std::string, std::string>>& pairs) {
  if (!store_ || !store_->enabled()) {
    return;
  }
  for (const auto& [overload_node, free_node] : pairs) {
    store_->InsertPair(overload_node, free_node);
    // Both sides of a fresh pair are now paired; reflect that on both records
    // (the overloaded node's own report may have pre-dated the pairing).
    store_->SetNodeState(overload_node, "paired");
    store_->SetNodeState(free_node, "paired");
  }
}

void ConnectorProxyServer::PersistNodeStatus(const std::string& node_name, int ping_ms,
                                             float load_status,
                                             const nlohmann::json& payload) {
  if (!store_ || !store_->enabled()) {
    return;
  }

  // The node reports its telemetry under "status" as a serialized JSON string
  // (SerializeHostTotalStatusJson). Accept an object too, for robustness.
  std::string status_json = "{}";
  if (payload.contains("status")) {
    const auto& s = payload.at("status");
    if (s.is_string()) {
      status_json = s.get<std::string>();
    } else if (s.is_object()) {
      status_json = s.dump();
    }
  }

  ConnectorNodeRecord record;
  record.node_name = node_name;
  record.ping = ping_ms;
  record.total_load = load_status;
  record.status_json = status_json;
  if (connector_.HasPair(node_name)) {
    record.state = "paired";
  } else if (ping_ms <= 0) {
    record.state = "unknown";
  } else if (load_status > 0.5f) {
    record.state = "overload";
  } else {
    record.state = "free";
  }
  store_->UpsertNode(record);
  store_->AppendNodeStatus(node_name, ping_ms, static_cast<double>(load_status),
                           status_json);
}

void ConnectorProxyServer::HandleMessage(const nlohmann::json &payload,
                                         std::weak_ptr<Session> sender)
{
  std::string type = payload.value("type", "");

  auto senderSession = std::static_pointer_cast<ConnectorSession>(sender.lock());
  if (!senderSession) {
    std::cerr << "Handle Status error: " << "Sender session is expired" << "\n";
    return;
  }


  if (type == "status") {
    try {
      // Extract payload data
      std::string node_name = payload.value("node_name", "");
      float load_status = payload.value("load", 0.0f);
      int ping = payload.value("ping", 0LL);

      // Call the corresponding node status handler
      HandleStatusUpdate(node_name,
                         senderSession,
                         load_status,
                         ping,
                         payload);

      SendStatus(node_name);

    } catch (const nlohmann::json::exception& e) {
      // Send bad request response on invalid JSON structure
      senderSession->SendStatusResponse(boost::beast::http::status::bad_request);

      std::cerr << "Handle Status error: " << e.what() << "\n";

    }
    return;
  }

  // 2. Redirect packet processing
  // If packet is intended for redirection, pass it to the paired session.
  const std::string pair_name = connector_.GetPair(senderSession->NodeMame());
  auto pair_it = sessions_.find(pair_name);
  if (pair_it != sessions_.end()) {
    if (auto target_pair = pair_it->second.lock()) {
      // Forward the request directly to the paired session's write loop
      target_pair->PlanToWrite(payload);
      return;
    }
  }
  // Pair session is missing, expired, or the sender has no connected peer.
  senderSession->SendStatusResponse(boost::beast::http::status::service_unavailable);
}

void ConnectorProxyServer::HandleError(const boost::system::error_code &ec,
                                       std::weak_ptr<Session> sender)
{
  auto senderRef = std::static_pointer_cast<ConnectorSession>(sender.lock());
  if (!senderRef) {
    return;  // session already destroyed; nothing to clean up
  }

  const bool clean_close = (ec == boost::beast::websocket::error::closed);
  if (!clean_close) {
    std::cerr << "[" << senderRef->NodeMame() << "] Handle Status error: "
              << ec.what() << "\n";
  }

  // Remember who was paired with the leaving node BEFORE removing it, so the
  // partner can be told the pair is gone. Without this the partner's
  // controller would stay in the Ready state even though the proxy dropped
  // the pair (it only learns pairing from proxystatus pushes).
  const std::string node_name = senderRef->NodeMame();
  const std::string partner_node = connector_.GetPair(node_name);

  // Drop the session on both clean close and error. The strong refs in
  // sessions_/active_sessions must go or the session (and its socket)
  // leaks; the node must also leave the pairing state so pairs are
  // recomputed without a ghost "overloaded" node.
  sessions_.erase(node_name);
  active_sessions.erase(senderRef);
  if (connector_.RemoveNode(NodeLocation{node_name, "", 0, 0.0f})) {
    const auto new_pairs = connector_.RecalculatePairs();
    PersistNewPairs(new_pairs);
  }

  // Persist the pair breakage (either orientation) and mark the node offline so
  // the record survives the disconnect.
  if (!node_name.empty()) {
    if (!partner_node.empty()) {
      store_->MarkPairBroken(node_name, partner_node);
      // The surviving partner is unpaired again; restore its availability state
      // from its last-known load so the record doesn't linger as "paired".
      if (auto partner = store_->LoadNode(partner_node)) {
        store_->SetNodeState(partner_node,
                             partner->total_load > 0.5 ? "overload" : "free");
      }
    }
    ConnectorNodeRecord offline;
    offline.node_name = node_name;
    offline.ping = 0;
    offline.state = "offline";
    store_->UpsertNode(offline);
  }

  // Re-notify the former partner so its status reflects the new (possibly
  // empty) pairing. RecalculatePairs already pushed any brand-new pair this
  // recompute established; this covers the "no replacement" case where the
  // partner would otherwise linger in Ready.
  if (!partner_node.empty()) {
    SendStatus(partner_node);
  }
}

} // namespace connector_server
} // namespace naim