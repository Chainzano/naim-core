#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/host/model_file_requests.h"
#include "naim/control/host/node_link_address.h"
#include "naim/control/host/node_peer_links.h"
#include "naim/control/host/node_transfer_tickets.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

using naim::controller::ControllerTimeSupport;
using naim::controller::ModelFileRequests;
using naim::controller::NodeLinkAddress;
using naim::controller::NodePeerLinks;
using naim::controller::NodeTransferTickets;
using naim::controller::ServiceOutcome;
using naim::controller::ServiceResult;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectStatus(const ServiceResult& result, ServiceOutcome outcome, const std::string& status) {
  Expect(result.outcome == outcome && result.payload.value("status", std::string{}) == status,
         "expected " + status + ", got " + result.payload.dump());
}

void AddNode(naim::ControllerStore& store, const std::string& name, const std::string& role) {
  naim::RegisteredHostRecord host;
  host.node_name = name;
  host.registration_state = "registered";
  host.session_state = "connected";
  host.session_expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.derived_role = role;
  host.capabilities_json = json{{"storage_root", "/srv/naim"}}.dump();
  store.UpsertRegisteredHost(host);
}

void AddLink(naim::ControllerStore& store, const std::string& node, const std::string& peer) {
  naim::HostPeerLinkRecord link;
  link.observer_node_name = node;
  link.peer_node_name = peer;
  link.peer_endpoint = "http://" + peer + ":29997";
  link.tcp_reachable = true;
  link.last_seen_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  link.last_probe_at = link.last_seen_at;
  store.UpsertHostPeerLink(link);
}

void TestPeerLinks(naim::ControllerStore& store) {
  const NodePeerLinks links(store);
  AddLink(store, "worker", "storage");
  Expect(!links.DirectEndpoint("worker", "storage").has_value() &&
             links.BuildPayload("worker").at("summary").at("partial") == 1,
         "a link that only one node sees is direct");
  AddLink(store, "storage", "worker");
  Expect(links.DirectEndpoint("worker", "storage") == "http://storage:29997",
         "two nodes that see each other have no direct link");
  const auto all = links.BuildPayload(std::nullopt);
  Expect(all.at("summary").at("direct") == 2 && all.at("node_name").is_null(),
         "wrong summary: " + all.dump());
}

void TestTickets(const std::string& db_path, naim::ControllerStore& store) {
  const NodeTransferTickets tickets(db_path, store);
  const json request{{"source_node_name", "storage"}, {"source_paths", {"models/a.gguf"}}};
  const auto issued = tickets.IssueFiles("worker", request);
  ExpectStatus(issued, ServiceOutcome::Ok, "issued");
  Expect(issued.payload.at("source_paths") == json{"/srv/naim/models/a.gguf"},
         "the path is not in the storage folder");
  const json ticket{{"ticket_id", issued.payload.at("ticket_id")}};
  ExpectStatus(tickets.CheckDownload("storage", ticket), ServiceOutcome::Ok, "valid");
  ExpectStatus(tickets.CheckDownload("worker", ticket), ServiceOutcome::Ok, "denied");
  for (const char* path : {"../a", "/etc/passwd", "models//a", "", "models\\a"}) {
    ExpectStatus(tickets.IssueFiles(
                     "worker", {{"source_node_name", "storage"}, {"source_paths", {path}}}),
                 ServiceOutcome::InvalidRequest, "bad_request");
  }
  ExpectStatus(tickets.IssueFiles("compute", {{"requester_node_name", "worker"},
                                              {"source_node_name", "storage"},
                                              {"source_paths", {"models/a.gguf"}}}),
               ServiceOutcome::InvalidRequest, "bad_request");
  ExpectStatus(tickets.IssueFiles("compute", request), ServiceOutcome::Ok, "not_available");

  json upload{{"target_node_name", "storage"},
              {"target_relative_path", "models/b.gguf"},
              {"sha256", std::string(64, 'a')},
              {"size_bytes", 7}};
  const auto target = tickets.IssueUpload("worker", upload);
  ExpectStatus(target, ServiceOutcome::Ok, "issued");
  const json upload_ticket{{"ticket_id", target.payload.at("ticket_id")}};
  ExpectStatus(tickets.CheckUpload("storage", upload_ticket), ServiceOutcome::Ok, "valid");
  ExpectStatus(tickets.CheckUpload("worker", upload_ticket), ServiceOutcome::Ok, "denied");
  upload["target_relative_path"] = "../b.gguf";
  ExpectStatus(tickets.IssueUpload("worker", upload), ServiceOutcome::InvalidRequest,
               "bad_request");
}

void TestModelFiles(naim::ControllerStore& store) {
  const ModelFileRequests requests(store);
  const std::string path = "/srv/naim/models/a.gguf";
  const auto queued = requests.RequestChunk(
      "worker", {{"source_node_name", "storage"}, {"source_path", path}, {"max_bytes", 0U}});
  ExpectStatus(queued, ServiceOutcome::Ok, "queued");
  Expect(queued.payload.at("max_bytes") == 4194304 && queued.payload.at("offset") == 0 &&
             queued.payload.at("source_path") == path,
         "wrong part of the file: " + queued.payload.dump());
  const json poll{{"assignment_id", queued.payload.at("assignment_id")}};
  ExpectStatus(requests.ReadChunk("worker", poll), ServiceOutcome::Ok, "pending");
  ExpectStatus(requests.ReadChunk("compute", poll), ServiceOutcome::Forbidden, "forbidden");
  ExpectStatus(requests.ReadManifest("worker", poll), ServiceOutcome::Ok, "not_found");
  ExpectStatus(requests.RequestChunk("worker", {{"requester_node_name", "compute"}}),
               ServiceOutcome::Forbidden, "forbidden");
  ExpectStatus(requests.RequestChunk("worker", {{"source_path", "/etc/passwd"}}),
               ServiceOutcome::Ok, "not_found");
  ExpectStatus(requests.RequestManifest("worker", json::object()), ServiceOutcome::Ok,
               "bad_request");
  const auto manifest = requests.RequestManifest(
      "worker", {{"source_node_name", "storage"}, {"source_paths", {path, path}}});
  ExpectStatus(manifest, ServiceOutcome::Ok, "queued");
  Expect(manifest.payload.at("source_paths") == json{path}, "a path is in the list two times");
}

void TestLinkAddress() {
  const auto updated = NodeLinkAddress::Update(R"({"gpu_count":1})", "192.168.0.7");
  Expect(updated.has_value() &&
             json::parse(*updated) == json{{"gpu_count", 1}, {"link_address", "192.168.0.7"}},
         "the address was not added");
  for (const char* address : {"192.168.0.7", "127.0.0.1", "0.0.0.0", "::1", "::", "host", ""}) {
    Expect(!NodeLinkAddress::Update(*updated, address).has_value(),
           std::string("the address changed to ") + address);
  }
}

}  // namespace

int node_transfer_tests() {
  naim::InitializeCrypto();
  const TestFolder folder("node-transfer");
  const auto db_path = folder.DatabasePath();
  naim::ControllerStore store(db_path);
  store.Initialize();
  AddNode(store, "worker", "compute");
  AddNode(store, "compute", "compute");
  AddNode(store, "storage", "storage");
  TestPeerLinks(store);
  TestTickets(db_path, store);
  TestModelFiles(store);
  TestLinkAddress();
  std::cout << "node transfer tests passed\n";
  return 0;
}
