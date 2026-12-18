#include "naim/connector/connector_server_tests.h"
#include "naim/connector/connector_store.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

namespace fs = std::filesystem;

using naim::connector_server::ConnectorNodeRecord;
using naim::connector_server::ConnectorStore;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct TempDir {
  fs::path path;
  TempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = fs::temp_directory_path() / ("cst_" + std::to_string(::getpid()) + "_" +
                                        std::to_string(stamp));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

}  // namespace

int connector_store_tests() {
  TempDir temp;
  const std::string db = (temp.path / "connector.sqlite").string();

  // 1. Node upsert + load; first_seen preserved across metric updates.
  {
    ConnectorStore store(db);
    store.Initialize();
    ConnectorNodeRecord node;
    node.node_name = "node-a";
    node.ping = 1;
    node.total_load = 0.2;
    node.state = "free";
    node.status_json = R"({"cpu":0.1,"gpu":0.2,"disk":0.3,"min":1,"max":2})";
    store.UpsertNode(node);

    auto loaded = store.LoadNode("node-a");
    Expect(loaded.has_value(), "node-a must be loaded after upsert");
    Expect(loaded->ping == 1, "node-a ping");
    Expect(loaded->total_load == 0.2, "node-a total_load");
    Expect(loaded->state == "free", "node-a state");
    Expect(loaded->status_json == node.status_json, "node-a status_json");
    Expect(!loaded->first_seen_at.empty(), "node-a first_seen_at set");
    Expect(!loaded->last_seen_at.empty(), "node-a last_seen_at set");

    node.total_load = 0.9;
    node.state = "overload";
    store.UpsertNode(node);
    auto updated = store.LoadNode("node-a");
    Expect(updated.has_value(), "node-a still loaded after update");
    Expect(updated->total_load == 0.9, "node-a updated total_load");
    Expect(updated->state == "overload", "node-a updated state");
    Expect(updated->first_seen_at == loaded->first_seen_at,
           "node-a first_seen_at preserved on update");

    auto all = store.LoadNodes();
    Expect(all.size() == 1, "exactly one node");
  }

  // 2. Pairs: insert, load (all/filtered), mark broken in either orientation.
  {
    ConnectorStore store(db);
    store.Initialize();
    const int id1 = store.InsertPair("over-1", "free-1");
    const int id2 = store.InsertPair("over-2", "free-2");
    Expect(id1 > 0 && id2 > 0 && id1 != id2, "distinct pair ids");

    Expect(store.LoadPairs().size() == 2, "two pairs total");
    Expect(store.LoadPairs(std::string("active")).size() == 2, "two active pairs");

    // Break the second pair using the reversed (free, overload) orientation.
    const int broken = store.MarkPairBroken("free-2", "over-2");
    Expect(broken == 1, "MarkPairBroken (reversed orientation) updates one row");

    Expect(store.LoadPairs(std::string("active")).size() == 1,
           "one active pair after break");
    auto broken_pairs = store.LoadPairs(std::string("broken"));
    Expect(broken_pairs.size() == 1, "one broken pair after break");
    Expect(broken_pairs.front().overload_node == "over-2" &&
               broken_pairs.front().free_node == "free-2",
           "broken pair content");
    Expect(!broken_pairs.front().broken_at.empty(), "broken pair broken_at set");
    Expect(!broken_pairs.front().established_at.empty(),
           "broken pair established_at set");

    // Breaking an already-broken pair changes nothing.
    Expect(store.MarkPairBroken("over-2", "free-2") == 0,
           "re-breaking a broken pair is a no-op");
  }

  // 3. Status history is capped per node.
  {
    ConnectorStore store(db, /*status_history_limit=*/3);
    store.Initialize();
    for (int i = 0; i < 10; ++i) {
      store.AppendNodeStatus("node-h", /*ping=*/1, /*total_load=*/0.5,
                             R"({"cpu":0.5,"gpu":0.5,"disk":0.5,"min":1,"max":2})");
    }
    auto history = store.LoadNodeStatus("node-h");
    Expect(history.size() == 3, "status history capped to 3 samples per node");
    Expect(!history.empty() && !history.front().status_json.empty(),
           "history sample carries telemetry");
  }

  // 4. Persistence across reopen (a fresh connection on the same file).
  {
    ConnectorStore store(db);
    store.Initialize();
    auto node = store.LoadNode("node-a");
    Expect(node.has_value(), "node-a persists across reopen");
    Expect(node->total_load == 0.9, "node-a persisted total_load");
    Expect(store.LoadPairs().size() == 2, "pairs persist across reopen");
    Expect(store.LoadNodeStatus("node-h").size() == 3, "history persists across reopen");
  }

  // 5. Disabled store (empty path) is a no-op and stores nothing.
  {
    ConnectorStore store("");
    store.Initialize();
    Expect(!store.enabled(), "empty-path store is disabled");
    ConnectorNodeRecord ghost;
    ghost.node_name = "ghost";
    store.UpsertNode(ghost);
    Expect(!store.LoadNode("ghost").has_value(), "disabled store stores no node");
    Expect(store.LoadPairs().empty(), "disabled store has no pairs");
    Expect(store.LoadNodes().empty(), "disabled store has no nodes");
  }

  std::printf("connector store (sqlite persistence): OK\n");
  return 0;
}
