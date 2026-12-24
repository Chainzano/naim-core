#include "naim/knowledge/client_sync_access.h"
#include "naim/knowledge/client_sync_access_codec.h"
#include "naim/runtime/knowledge/knowledge_store.h"
#include "naim/runtime/knowledge/knowledge_store_keys.h"
#include "naim/runtime/knowledge/rocksdb_json_repository.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <memory>

#include <rocksdb/db.h>
#include <rocksdb/transaction_log.h>
#include <rocksdb/write_batch.h>

#include "naim/security/crypto_utils.h"
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace {
using nlohmann::json;
using Access = naim::knowledge::ClientSyncAccessContext;
using Store = naim::knowledge_runtime::KnowledgeStore;

void Expect(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

template <class Exception, class Function>
void ExpectThrows(Function&& function, const char* message) {
  try {
    function();
  } catch (const Exception&) {
    return;
  }
  throw std::runtime_error(message);
}

class TemporaryDirectory final {
 public:
  TemporaryDirectory() : path_(std::filesystem::temp_directory_path() /
      ("naim-client-sync-access-" + std::to_string(
          std::chrono::steady_clock::now().time_since_epoch().count()))) {}
  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }
  const std::filesystem::path& path() const { return path_; }
 private:
  std::filesystem::path path_;
};

json Block(const std::string& id, const std::string& text = "public fixture") {
  return {{"block_id", id}, {"knowledge_id", id}, {"title", id}, {"body", text}};
}
json Relation(const std::string& id, const std::string& from, const std::string& to) {
  return {{"relation_id", id}, {"from_block_id", from}, {"to_block_id", to}, {"type", "related"}};
}
json Write(const std::string& type, const std::string& id, const json& payload,
           const std::string& operation = "upsert", const std::string& hash = "") {
  return {{"outbox_id", "outbox-" + id}, {"entity_type", type}, {"entity_id", id},
          {"operation", operation}, {"base_hash", hash}, {"payload", payload}};
}
json Push(Store& store, const Access& access, const json& writes) {
  return store.ClientSyncPush({{"writes", writes}, {"protocol_version", 2}},
                              access);
}
json Read(Store& store, const std::string& id) { return store.ReadBlock(id).at("block"); }
std::set<std::string> Ids(const json& page, const char* collection, const char* field) {
  std::set<std::string> result;
  for (const auto& row : page.at(collection)) result.insert(row.at(field).get<std::string>());
  return result;
}

// The data of a subject stays closed for the generic writes of an access key,
// also after the subject deleted it.
void DeletedSubjectDataStaysClosedTest() {
  TemporaryDirectory directory;
  Store store(directory.path());
  store.Open();
  const Access alice{"plane-one", "external_subject:stable-service:alice", {}, true, true, true};
  const auto closed = [](json request) {
    request["private_closed"] = true;
    return request;
  };
  Push(store, alice, json::array({Write("kv_block", "note", Block("note"))}));
  const auto refused = [&] {
    auto next = Block("next");
    next["knowledge_id"] = "note";
    return store.WriteBlock(closed(Block("note"))).value("error", "") == "write_refused" &&
           store.WriteBlock(closed(next)).value("error", "") == "write_refused" &&
           store.PurgeBlocks(closed({{"block_ids", json::array({"note"})}})).value("error", "") ==
               "write_refused";
  };
  Expect(refused(), "the data of a subject must stay closed");
  const auto hash = naim::ComputeSha256Hex(Read(store, "note").dump());
  const auto deletion = Write("kv_block", "note", json::object(), "delete", hash);
  Expect(Push(store, alice, json::array({deletion})).at("accepted_outbox_ids").size() == 1,
         "the subject must delete its block");
  Expect(refused(), "deleted data of a subject must stay closed");
  store.PurgeBlocks({{"block_ids", json::array({"note"})}});
  auto next = Block("next");
  next["knowledge_id"] = "note";
  Expect(store.WriteBlock(closed(next)).value("error", "") == "write_refused" &&
             store.WriteBlock(next).contains("block"),
         "only an administrator must write a knowledge object of a subject after a purge");
}

// A push with writes that the store cannot do gives a result for each
// write: stored, or a conflict with its reason.
void BadWriteKeepsTheBatchResultTest() {
  TemporaryDirectory directory;
  Store store(directory.path());
  store.Open();
  for (const auto* id : {"first", "second"}) store.WriteBlock(Block(id));
  const auto stored = store.WriteRelation(Relation("used", "first", "second")).at("relation");
  auto mistyped = Relation("mistyped", "first", "second");
  mistyped["confidence"] = "high";
  auto unindexed = Block("unindexed");
  unindexed["text_index_mode"] = "some";
  auto moved = Block("first");
  moved["knowledge_id"] = "another";
  auto outdated = Block("second", "new text");
  outdated["expected_version_id"] = "v-old";
  const auto writes = json::array({
      Write("kv_block", "before", Block("before")),
      Write("kv_block", "unindexed", unindexed),
      Write("kv_block", "first", moved),
      Write("kv_block", "second", outdated),
      Write("kv_relation", "", json::object(), "delete"),
      Write("kv_relation", "open", Relation("open", "", "second")),
      Write("kv_relation", "used", Relation("used", "second", "first")),
      Write("kv_relation", "mistyped", mistyped),
      Write("kv_relation", "after", Relation("after", "before", "second")),
  });
  const auto reasons = [](const json& result) {
    std::map<std::string, std::string> found;
    for (const auto& row : result.at("conflicts"))
      found[row.at("entity_id").get<std::string>()] = row.at("reason").get<std::string>();
    return found;
  };
  const auto result = store.ClientSyncPush({{"writes", writes}});
  Expect(result.at("status") == "conflicts" &&
             result.at("accepted_outbox_ids") == json::array({"outbox-before", "outbox-after"}),
         "the answer must name the stored writes of a batch with bad writes");
  Expect(reasons(result) == std::map<std::string, std::string>{{"unindexed", "invalid_block"},
                                                               {"first", "knowledge_changed"},
                                                               {"second", "version_conflict"},
                                                               {"", "invalid_write"},
                                                               {"open", "invalid_relation"},
                                                               {"used", "relation_exists"},
                                                               {"mistyped", "invalid_relation"}},
         "the answer must give the reason for each write that is not stored");
  const auto same = Write("kv_relation", "used", Relation("used", "first", "second"));
  const auto again = store.ClientSyncPush({{"writes", json::array({same})}});
  Expect(again.at("accepted_outbox_ids") == json::array({"outbox-used"}) &&
             again.at("conflicts").empty(),
         "the same relation sent again must be accepted");
  Expect(result.at("conflicts").at(5).at("remote_payload") == stored &&
             Ids(store.ClientSyncExport(json::object()), "relations", "relation_id") ==
                 std::set<std::string>{"after", "used"},
         "a bad relation must not change the stored relations");

  // The same batch on the path of a plane.
  const auto limited = store.ClientSyncPush({{"writes", json::array({
      Write("kv_block", "plane-note", Block("plane-note")),
      Write("kv_relation", "plane-open", Relation("plane-open", "", "plane-note")),
      Write("kv_relation", "plane-edge", Relation("plane-edge", "plane-note", "second")),
  })}, {"plane_id", "plane-one"}, {"plane_only", true}});
  Expect(limited.at("accepted_outbox_ids") ==
                 json::array({"outbox-plane-note", "outbox-plane-edge"}) &&
             limited.at("conflicts").size() == 1,
         "a batch on the path of a plane must name its stored writes");

  // A batch of an account is checked in full before its first write.
  const Access alice{"plane-one", "external_subject:stable-service:alice", {}, true, true, true};
  auto unnamed = Write("kv_relation", "own-edge", Relation("own-edge", "own", "own"));
  unnamed.erase("outbox_id");
  mistyped["from_block_id"] = mistyped["to_block_id"] = "own";
  for (const auto& bad : {unnamed, Write("kv_relation", "mistyped", mistyped),
                          Write("kv_block", "unindexed", unindexed)}) {
    ExpectThrows<std::invalid_argument>(
        [&] { Push(store, alice, json::array({Write("kv_block", "own", Block("own")), bad})); },
        "a write that is not valid must be refused");
    Expect(!store.ReadBlock("own").contains("block"),
           "a refused batch of an account must store nothing");
  }
  // A fault that depends on a stored record keeps the result of the others.
  Push(store, alice, json::array({Write("kv_block", "own", Block("own"))}));
  auto renamed = Block("own");
  renamed["knowledge_id"] = "another";
  for (const std::string hash : {"", "outdated"}) {
    const auto mixed = Push(store, alice, json::array({
        Write("kv_block", "more" + hash, Block("more" + hash)),
        Write("kv_block", "own", renamed, "upsert", hash)}));
    Expect(mixed.at("accepted_outbox_ids") == json::array({"outbox-more" + hash}) &&
               mixed.at("conflicts").at(0).at("reason") ==
                   (hash.empty() ? "knowledge_changed" : "remote_changed") &&
               mixed.at("conflicts").at(0).at("remote_payload").at("_sync_visibility") ==
                   "subject",
           "a changed knowledge object must be a conflict of one write");
  }
  auto bob = alice;
  bob.owner_scope = "external_subject:stable-service:bob";
  for (const auto& guess : {Block("own"), renamed}) {
    ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
        [&] { Push(store, bob, json::array({Write("kv_block", "own", guess)})); },
        "a block of another account must give the same refusal for each knowledge id");
  }
  auto untyped = Write("kv_block", "late", Block("late"));
  untyped["base_hash"] = nullptr;
  ExpectThrows<std::invalid_argument>(
      [&] {
        store.ClientSyncPush(
            {{"writes", json::array({Write("kv_block", "early", Block("early")), untyped})}});
      },
      "a push with a field of a wrong type must be refused");
  ExpectThrows<std::invalid_argument>(
      [&] {
        Push(store, alice,
             json::array({Write("kv_block", "early", Block("early")), untyped}));
      },
      "a push of an account with a field of a wrong type must be refused");
  Expect(!store.ReadBlock("early").contains("block"),
         "a push with a field of a wrong type must store nothing");
  // The server sets these fields, and a delete does not use the record.
  auto own = Block("own");
  own["owner_plane_id"] = 5;
  Push(store, alice, json::array({Write("kv_block", "own", own)}));
  const auto deletion = Write("kv_block", "own", {{"title", nullptr}}, "delete");
  Expect(Push(store, alice, json::array({deletion})).at("accepted_outbox_ids").size() == 1,
         "fields that the server does not use must not refuse a write");
}

// An empty knowledge id gets a default id. The owner check must use that id.
void DefaultKnowledgeIdHasAnOwnerTest() {
  TemporaryDirectory directory;
  Store store(directory.path());
  store.Open();
  const Access alice{"plane-one", "external_subject:stable-service:alice", {}, true, true, true};
  auto bob = alice;
  bob.owner_scope = "external_subject:stable-service:bob";
  const auto unnamed = [](const std::string& id) {
    auto block = Block(id);
    block["knowledge_id"] = "";
    return block;
  };
  const auto head = [&] {
    return store.ResolveHead("knowledge.note").at("head").at("head_block_id").get<std::string>();
  };
  auto named = Block("bob-note");
  named["knowledge_id"] = "knowledge.note";
  Push(store, bob, json::array({Write("kv_block", "bob-note", named)}));
  ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
      [&] { Push(store, alice, json::array({Write("kv_block", "note", unnamed("note"))})); },
      "a default knowledge id of another account must be refused");
  Expect(head() == "bob-note", "the head of another account must stay");

  // Each account writes and updates its own blocks with a default id.
  for (const auto& [account, id] : {std::pair{alice, "alice-own"}, std::pair{bob, "bob-own"}}) {
    for (const auto* text : {"first text", "second text"}) {
      auto block = unnamed(id);
      block["body"] = text;
      const auto result = Push(store, account, json::array({Write("kv_block", id, block)}));
      Expect(result.at("accepted_outbox_ids").size() == 1 &&
                 Read(store, id).at("knowledge_id") == std::string("knowledge.") + id &&
                 Read(store, id).at("body") == text,
             "an account must write its own block with a default knowledge id");
    }
  }
  auto claimed = Block("claimed");
  claimed["knowledge_id"] = "knowledge.alice-own";
  ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
      [&] { Push(store, bob, json::array({Write("kv_block", "claimed", claimed)})); },
      "a default knowledge id must have its owner");

  // Two blocks of two accounts in one knowledge object: a deletion of one of
  // them does not change the owner of the object.
  auto shared = unnamed("note");
  shared["owner_plane_id"] = alice.plane_id;
  shared["scope_ids"] = json::array({alice.owner_scope});
  store.WriteBlock(shared);
  Push(store, alice, json::array({Write("kv_block", "note", json::object(), "delete")}));
  named["body"] = "after the deletion";
  Expect(Push(store, bob, json::array({Write("kv_block", "bob-note", named)}))
                 .at("accepted_outbox_ids").size() == 1 && head() == "bob-note",
         "the owner of a knowledge object must keep it");

  // A new block without ids gets its block id before the check.
  auto bare = Block("bare");
  bare["knowledge_id"] = "knowledge.";
  Push(store, alice, json::array({Write("kv_block", "bare", bare)}));
  const json fresh{{"title", "no id"}, {"private_closed", true}};
  Expect(store.WriteBlock(fresh).contains("block"), "a new block without ids must stay open");
  const auto pushed = store.ClientSyncPush(
      {{"writes", json::array({Write("kv_block", "", {{"title", "pushed"}})})}});
  Expect(pushed.at("accepted_outbox_ids").size() == 1 && !store.ReadBlock("").contains("block"),
         "a pushed block without ids must get an id");
  store.WriteOverlay({{"plane_id", "plane-one"}, {"capsule_id", "c"}, {"confidence", 0.9},
                      {"plane_only", true},
                      {"proposed_blocks", json::array({{{"title", "no id"}, {"body", "b"}}})}});
  Expect(store.TriggerReplicaMerge({{"plane_id", "plane-one"}, {"capsule_id", "c"}})
                 .at("accepted") == 1,
         "a proposal of a new block without ids must stay open");
}

void TwoTenantIsolationTest() {
  TemporaryDirectory directory;
  Store store(directory.path());
  store.Open();
  Access alice{"plane-one", "external_subject:stable-service:alice", {"shared-1", "shared-2"}, true, true, true};
  auto bob = alice;
  bob.owner_scope = "external_subject:stable-service:bob";
  auto other_plane = alice;
  other_plane.plane_id = "plane-two";

  for (const auto &unsupported : json::array(
           {json{{"writes", json::array()}},
            json{{"writes", json::array()}, {"protocol_version", 1}}})) {
    ExpectThrows<std::invalid_argument>(
        [&] { store.ClientSyncPush(unsupported, alice); },
        "an unsupported receipt protocol must fail before a scoped write");
  }
  store.WriteBlock(Block("shared-1"));
  store.WriteBlock(Block("shared-2"));
  store.WriteBlock(Block("legacy-unknown", "LEGACY_PRIVATE_CANARY"));
  store.WriteRelation(Relation("shared-edge", "shared-1", "shared-2"));
  auto bob_block = Block("bob-1", "BOB_PRIVATE_CANARY");
  bob_block["principal_id"] = "bob";
  Push(store, bob, json::array({Write("kv_block", "bob-1", bob_block)}));
  auto alice_block = Block("alice-1", "ALICE_PRIVATE_CANARY");
  alice_block["principal_id"] = "untrusted-client-label";
  alice_block["owner_plane_id"] = "plane-two";
  alice_block["scope_ids"] = json::array({bob.owner_scope});
  alice_block["working_state"] = {{"stage", "active"}};
  const auto created = Push(store, alice, json::array({
      Write("kv_relation", "alice-edge", Relation("alice-edge", "alice-1", "alice-2")),
      Write("kv_block", "alice-2", Block("alice-2")),
      Write("kv_block", "alice-1", alice_block)}));
  Expect(created.at("accepted_outbox_ids").size() == 3,
         "a relation before its new block endpoints must succeed");
  Expect(created.at("accepted_versions").size() == 3,
         "each acknowledged write must return its exact stored version");
  for (const auto &version : created.at("accepted_versions")) {
    if (version.at("entity_type") == "kv_block") {
      const auto current =
          Read(store, version.at("entity_id").get<std::string>());
      Expect(version.at("hash") == naim::ComputeSha256Hex(current.dump()),
             "block acknowledgement must use the actual canonical server hash");
    } else {
      const auto exported = store.ClientSyncExport(json::object(), alice);
      const auto found = std::find_if(
          exported.at("relations").begin(), exported.at("relations").end(),
          [&](const json &row) {
            return row.at("relation_id") == version.at("entity_id");
          });
      Expect(found != exported.at("relations").end() &&
                 version.at("hash") == found->at("_sync_hash"),
             "relation acknowledgement must use the exported metadata version");
    }
  }
  const auto canonical = Read(store, "alice-1");
  Expect(canonical.at("owner_plane_id") == alice.plane_id &&
      canonical.at("scope_ids") == json::array({alice.owner_scope}),
      "trusted subject context must replace payload ownership claims");
  Expect(canonical.at("payload").at("_maglev_client_record").at("working_state") ==
      alice_block.at("working_state"), "client memory metadata must survive the canonical codec");
  const auto page = store.ClientSyncExport(json::object(), alice);
  Expect(page.at("sync_identity") ==
             naim::knowledge::ClientSyncAccessCodec{}.SyncIdentity(alice) &&
             created.at("sync_identity") == page.at("sync_identity"),
         "export and push must identify the same authenticated remote namespace");
  Expect(Ids(page, "blocks", "block_id") == std::set<std::string>{"alice-1", "alice-2", "shared-1", "shared-2"},
         "Alice must receive only her records and selected shared records");
  Expect(Ids(page, "relations", "relation_id") == std::set<std::string>{"alice-edge", "shared-edge"},
         "Alice must receive only relations with two visible endpoints");
  Expect(page.dump().find("BOB_PRIVATE_CANARY") == std::string::npos &&
      page.dump().find("LEGACY_PRIVATE_CANARY") == std::string::npos,
      "private and uncertain legacy data must not escape in export metadata");
  Expect(Ids(store.ClientSyncExport(json::object(), bob), "blocks", "block_id") ==
      std::set<std::string>{"bob-1", "shared-1", "shared-2"}, "Bob must have a separate namespace");
  Expect(Ids(store.ClientSyncExport(json::object(), other_plane), "blocks", "block_id") ==
      std::set<std::string>{"shared-1", "shared-2"}, "the owner scope must not bypass the plane boundary");

  using Denied = naim::knowledge::ClientSyncAccessDenied;
  for (const auto& write : json::array({
      Write("kv_block", "bob-1", Block("bob-1"), "upsert", "stale"),
      Write("kv_block", "bob-1", json::object(), "delete"),
      Write("kv_block", "shared-1", Block("shared-1")),
      Write("kv_relation", "foreign-edge", Relation("foreign-edge", "alice-1", "bob-1"))})) {
    ExpectThrows<Denied>([&] { Push(store, alice, json::array({write})); },
                         "foreign ownership must fail before mutation or conflict disclosure");
  }
  auto alias = Block("alias-block");
  alias["knowledge_id"] = "bob-1";
  ExpectThrows<Denied>([&] {
    Push(store, alice, json::array({Write("kv_block", "must-not-exist", Block("must-not-exist")),
        Write("kv_block", "alias-block", alias)}));
  }, "a foreign knowledge head alias must reject the complete batch before writes");
  Expect(store.ReadBlock("must-not-exist").value("error", "") == "not_found",
         "preflight failure must not persist an earlier batch write");
  const auto conflict = Push(store, alice, json::array({
      Write("kv_block", "alice-1", Block("alice-1", "replacement"), "upsert", "stale")}));
  Expect(conflict.at("conflicts").size() == 1 &&
      conflict.at("conflicts")[0].at("remote_payload").at("body") == "ALICE_PRIVATE_CANARY",
      "a subject can inspect its own conflict");
  Expect(conflict.at("conflicts")[0].at("remote_payload").at("_sync_hash") ==
             naim::ComputeSha256Hex(Read(store, "alice-1").dump()) &&
             conflict.at("conflicts")[0].at("remote_payload").at("_sync_owner_scope") ==
                 alice.owner_scope,
         "a block conflict must carry the actual server base hash and authenticated owner");
  const auto bob_before_collision = Read(store, "bob-1");
  ExpectThrows<Denied>([&] {
    Push(store, alice, json::array({Write("kv_block", "bob-1", Block("bob-1", "replacement"))}));
  }, "an identical local ID from another subject must fail before mutation");
  Expect(Read(store, "bob-1") == bob_before_collision,
         "a denied ID collision must preserve the other subject's record");
  auto write_only = alice;
  write_only.may_read = false;
  const auto hidden_conflict = Push(store, write_only, json::array({
      Write("kv_block", "alice-1", Block("alice-1"), "upsert", "stale")}));
  Expect(hidden_conflict.at("conflicts")[0].at("remote_payload").empty(),
         "write authority alone must not disclose a conflict record");
  ExpectThrows<Denied>([&] { store.ClientSyncExport(json::object(), write_only); },
                       "write authority alone must not grant export");
  const auto before = store.ClientSyncExport(json::object(), alice);
  store.WriteRelation(Relation("hidden-selected-edge", "shared-1", "bob-1"));
  const auto after = store.ClientSyncExport(json::object(), alice);
  Expect(before.at("blocks") == after.at("blocks") && before.at("relations") == after.at("relations") &&
      before.at("revision") == after.at("revision"),
      "a selected shared origin must not reveal its private destination or alter the visible revision");
  Expect(store.ReadBlock("legacy-unknown").contains("block"),
         "uncertain legacy data must remain stored");

  auto private_selection = alice;
  private_selection.selected_knowledge_ids.push_back("bob-1");
  Expect(!Ids(store.ClientSyncExport(json::object(), private_selection), "blocks", "block_id").contains("bob-1"),
         "an operator selection must not override an explicit foreign private scope");
  auto marked_shared = Block("marked-shared");
  marked_shared["payload"] = {{"principal_id", "legacy-bob"}};
  store.WriteBlock(marked_shared);
  private_selection.selected_knowledge_ids.push_back("marked-shared");
  Expect(!Ids(store.ClientSyncExport(json::object(), private_selection), "blocks", "block_id").contains("marked-shared"),
         "a selected record with a private marker must remain private");
}

void CursorAndConflictTest() {
  TemporaryDirectory directory;
  Store store(directory.path());
  store.Open();
  Access alice{"plane-one", "external_subject:stable-service:alice", {}, true, true, true};
  auto bob = alice;
  bob.owner_scope = "external_subject:stable-service:bob";
  Push(store, alice, json::array({Write("kv_block", "a-1", Block("a-1")),
      Write("kv_block", "a-2", Block("a-2")), Write("kv_block", "a-3", Block("a-3"))}));
  auto first = store.ClientSyncExport({{"limit", 1}, {"include_relations", false}}, alice);
  const auto cursor = first.at("block_next_cursor").get<std::string>();
  Expect(!cursor.empty(), "a partial subject page must return a cursor");
  std::set<std::string> ids = Ids(first, "blocks", "block_id");
  unsigned pages = 1;
  while (!first.at("blocks_complete").get<bool>()) {
    Expect(++pages <= 5, "subject pagination must finish without a cursor loop");
    first = store.ClientSyncExport({{"limit", 1}, {"include_relations", false},
        {"block_start_after", first.at("block_next_cursor")}}, alice);
    for (const auto& id : Ids(first, "blocks", "block_id")) {
      Expect(ids.insert(id).second, "subject pagination must not repeat a record");
    }
  }
  Expect(ids == std::set<std::string>{"a-1", "a-2", "a-3"}, "subject pagination must retain every record");
  for (const auto& context : {bob, Access{"other-plane", alice.owner_scope, {}, true, true, true},
                             Access{alice.plane_id, alice.owner_scope, {"new-selection"}, true, true, true}}) {
    ExpectThrows<std::invalid_argument>([&] {
      store.ClientSyncExport({{"block_start_after", cursor}}, context);
    }, "a cursor must be bound to owner, plane and operator selection");
  }
  ExpectThrows<std::invalid_argument>([&] {
    store.ClientSyncExport({{"relation_start_after", cursor}}, alice);
  }, "a block cursor must not become a relation cursor");
  ExpectThrows<std::invalid_argument>([&] {
    store.ClientSyncExport({{"block_start_after", cursor + "!"}}, alice);
  }, "a modified cursor must fail");
  Push(store, alice, json::array({Write("kv_block", "a-3", json::object(), "delete")}));
  const auto reply = Push(store, alice, json::array({
      Write("kv_relation", "must-not-dangle", Relation("must-not-dangle", "a-1", "a-3")),
      Write("kv_block", "a-3", Block("a-3"), "upsert", "stale-tombstone")}));
  Expect(Ids(store.ClientSyncExport(json::object(), alice), "relations", "relation_id").empty() &&
      std::find(reply.at("accepted_outbox_ids").begin(), reply.at("accepted_outbox_ids").end(),
                "outbox-must-not-dangle") == reply.at("accepted_outbox_ids").end(),
      "a conflicted deleted endpoint must not accept a dangling relation");
  Expect(!Ids(store.ClientSyncExport(json::object()), "relations", "relation_id").contains("must-not-dangle"),
         "a conflicted endpoint must not create a hidden persistent relation");
  const auto deleted = Push(store, alice, json::array({Write("kv_block", "a-2", json::object(), "delete")}));
  const auto repeated = Push(store, alice, json::array({Write("kv_block", "a-2", json::object(), "delete")}));
  Expect(deleted.at("accepted_outbox_ids") == repeated.at("accepted_outbox_ids"),
         "an owned block deletion must be idempotent");
  Expect(
      deleted.at("accepted_versions") == repeated.at("accepted_versions") &&
          deleted.at("accepted_versions").size() == 1,
      "a repeated deletion must return the same exact stored version receipt");
}
const json& FindRow(const json& page, const char* collection, const char* field,
                    const std::string& id) {
  for (const auto& row : page.at(collection)) {
    if (row.at(field) == id) return row;
  }
  throw std::runtime_error("Expected subject sync record is missing");
}

void RelationMetadataVersionTest() {
  TemporaryDirectory directory;
  Store store(directory.path());
  store.Open();
  Access alice{"plane-one", "external_subject:stable-service:alice", {}, true, true, true};
  auto bob = alice;
  bob.owner_scope = "external_subject:stable-service:bob";
  Push(store, alice, json::array({Write("kv_block", "version-a", Block("version-a")),
      Write("kv_block", "version-b", Block("version-b"))}));
  auto relation = Relation("version-edge", "version-a", "version-b");
  relation["created_at"] = "2026-10-28T10:00:00Z";
  relation["updated_at"] = "2026-10-28T10:01:00Z";
  relation["provenance"] = {{"device", "device-a"}};
  Push(store, alice, json::array({Write("kv_relation", "version-edge", relation)}));
  const auto device_a = FindRow(store.ClientSyncExport(json::object(), alice),
      "relations", "relation_id", "version-edge");
  relation["updated_at"] = "2026-10-28T10:02:00Z";
  relation["provenance"] = {{"device", "device-b"}};
  const auto update = Push(store, alice, json::array({Write("kv_relation", "version-edge", relation,
      "upsert", device_a.at("_sync_hash").get<std::string>())}));
  Expect(update.at("conflicts").empty(), "a current same-subject device version must permit a metadata update");
  const auto device_b = FindRow(store.ClientSyncExport(json::object(), alice),
      "relations", "relation_id", "version-edge");
  Expect(device_b.at("_sync_hash") != device_a.at("_sync_hash"),
         "relation versions must change when only retained client metadata changes");
  const auto conflict = Push(store, alice, json::array({Write("kv_relation", "version-edge", relation,
      "upsert", device_a.at("_sync_hash").get<std::string>())}));
  Expect(conflict.at("accepted_outbox_ids").empty() && conflict.at("conflicts").size() == 1 &&
      conflict.at("conflicts")[0].at("remote_payload") == device_b,
      "a stale device must receive the complete current relation wire record without an overwrite");
  auto write_only = alice;
  write_only.may_read = false;
  const auto hidden = Push(store, write_only, json::array({Write("kv_relation", "version-edge", relation,
      "upsert", device_a.at("_sync_hash").get<std::string>())}));
  Expect(hidden.at("accepted_outbox_ids").empty() && hidden.at("conflicts")[0].at("remote_payload").empty(),
         "metadata version conflicts must not grant read authority to a write-only device");
  relation["owner_scope"] = bob.owner_scope;
  relation["principal_id"] = "bob";
  relation["provenance"] = {{"device", "untrusted-label"}};
  Expect(Push(store, alice, json::array({Write("kv_relation", "version-edge", relation, "upsert",
      device_b.at("_sync_hash").get<std::string>())})).at("conflicts").empty(),
      "the current wire version must remain usable for the authenticated owner");
  Expect(Ids(store.ClientSyncExport(json::object(), bob), "relations", "relation_id").empty(),
         "retained client metadata must not transfer relation ownership");
  ExpectThrows<naim::knowledge::ClientSyncAccessDenied>([&] {
    Push(store, bob, json::array({Write("kv_relation", "version-edge", relation, "upsert", "stale")}));
  }, "a foreign device must fail before a metadata conflict can disclose the record");
  const auto current = FindRow(store.ClientSyncExport(json::object(), alice),
      "relations", "relation_id", "version-edge");
  const auto first_delete = store.DeleteRelation("version-edge", {{"reason", "synthetic operator deletion"}});
  const auto tombstone = FindRow(store.ClientSyncExport(json::object(), alice),
      "relations", "relation_id", "version-edge");
  const auto deleted_conflict = Push(store, alice, json::array({Write("kv_relation", "version-edge", relation,
      "upsert", current.at("_sync_hash").get<std::string>())}));
  Expect(deleted_conflict.at("accepted_outbox_ids").empty() &&
      deleted_conflict.at("conflicts")[0].at("remote_payload") == tombstone && tombstone.size() == 5 &&
      tombstone.at("_sync_owner_scope") == alice.owner_scope,
      "a deleted relation conflict must use the same minimal wire record and version as export");
  Expect(Push(store, alice, json::array({Write("kv_relation", "version-edge", relation, "upsert",
      tombstone.at("_sync_hash").get<std::string>())})).at("conflicts").empty(),
      "an exported deletion version must permit an authorized resurrection");
  const auto second_delete = store.DeleteRelation("version-edge", {{"reason", "synthetic operator deletion"}});
  const auto second_tombstone = FindRow(store.ClientSyncExport(json::object(), alice),
      "relations", "relation_id", "version-edge");
  const auto check_stale_deletion = [&](const json& stale, const json& latest) {
    const auto stale_write = Write("kv_relation", "version-edge", relation, "upsert",
        stale.at("_sync_hash").get<std::string>());
    const auto rejected = Push(store, alice, json::array({stale_write}));
    Expect(rejected.at("accepted_outbox_ids").empty() && rejected.at("conflicts").size() == 1 &&
        rejected.at("conflicts")[0].at("remote_payload") == latest &&
        stale.at("_sync_hash") != latest.at("_sync_hash") && latest.size() == 5 &&
        latest.at("_sync_owner_scope") == alice.owner_scope,
        "a stale deletion generation must not resurrect a relation after another deletion");
    const auto hidden = Push(store, write_only, json::array({stale_write}));
    Expect(hidden.at("accepted_outbox_ids").empty() && hidden.at("conflicts")[0].at("remote_payload").empty(),
        "a write-only stale deletion conflict must not disclose a record");
    Expect(Push(store, alice, json::array({Write("kv_relation", "version-edge", relation, "upsert",
        latest.at("_sync_hash").get<std::string>())})).at("conflicts").empty(),
        "the current deletion generation must permit an authorized resurrection");
  };
  check_stale_deletion(tombstone, second_tombstone);
  Expect(first_delete.at("relations")[0].at("delete_event_id") !=
      second_delete.at("relations")[0].at("delete_event_id"),
      "canonical direct deletions must store distinct trusted generation IDs");
  const auto cascade = [&] {
    store.DeleteBlock("version-b", {{"reason", "synthetic endpoint deletion"}});
    const auto page = store.ClientSyncExport(json::object(), alice);
    const auto deleted_relation = FindRow(page, "relations", "relation_id", "version-edge");
    const auto deleted_block = FindRow(page, "blocks", "block_id", "version-b");
    Expect(Push(store, alice, json::array({Write("kv_block", "version-b", Block("version-b"), "upsert",
        deleted_block.at("_sync_hash").get<std::string>())})).at("conflicts").empty(),
        "the current endpoint deletion version must permit endpoint restoration");
    return deleted_relation;
  };
  const auto first_cascade = cascade();
  Expect(Push(store, alice, json::array({Write("kv_relation", "version-edge", relation, "upsert",
      first_cascade.at("_sync_hash").get<std::string>())})).at("conflicts").empty(),
      "the first cascaded deletion version must permit relation restoration");
  const auto second_cascade = cascade();
  check_stale_deletion(first_cascade, second_cascade);
}

void DeletionPropagationTest() {
  TemporaryDirectory directory;
  Store store(directory.path());
  store.Open();
  Access alice{"plane-one", "external_subject:stable-service:alice", {}, true, true, true};
  auto bob = alice;
  bob.owner_scope = "external_subject:stable-service:bob";
  auto other_plane = alice;
  other_plane.plane_id = "plane-two";
  using Denied = naim::knowledge::ClientSyncAccessDenied;
  for (const auto& subject : {alice, bob}) {
    const std::string prefix = subject.owner_scope == alice.owner_scope ? "a" : "b";
    Push(store, subject, json::array({Write("kv_block", prefix + "1", Block(prefix + "1", "PRIVATE_DELETE_CANARY")),
        Write("kv_block", prefix + "2", Block(prefix + "2")),
        Write("kv_relation", prefix + "-edge", Relation(prefix + "-edge", prefix + "1", prefix + "2"))}));
  }
  const auto device_b_before = store.ClientSyncExport(json::object(), alice);
  Expect(Ids(device_b_before, "blocks", "block_id") == std::set<std::string>{"a1", "a2"} &&
      Ids(device_b_before, "relations", "relation_id").contains("a-edge"),
      "a second device for the same subject must receive active records");
  Push(store, alice, json::array({Write("kv_relation", "a-edge", json::object(), "delete")}));
  const auto deleted_edge = FindRow(store.ClientSyncExport(json::object(), alice),
      "relations", "relation_id", "a-edge");
  Expect(deleted_edge.at("deleted") == true && deleted_edge.size() == 5 &&
      deleted_edge.at("_sync_owner_scope") == alice.owner_scope &&
      !deleted_edge.contains("from_block_id") && !deleted_edge.contains("payload"),
      "a second device must receive a minimal private relation deletion");
  for (const auto& foreign : {bob, other_plane}) {
    Expect(!Ids(store.ClientSyncExport(json::object(), foreign), "relations", "relation_id").contains("a-edge"),
           "foreign users and planes must not receive private relation deletions");
    ExpectThrows<Denied>([&] {
      Push(store, foreign, json::array({Write("kv_relation", "a-edge", Relation("a-edge", "b1", "b2"), "upsert", "stale")}));
    }, "a deleted foreign relation ID must remain owned before conflicts");
  }
  const auto stale_edge = Push(store, alice, json::array({
      Write("kv_relation", "a-edge", Relation("a-edge", "a1", "a2"), "upsert", "stale")}));
  Expect(stale_edge.at("conflicts").size() == 1 && stale_edge.at("accepted_outbox_ids").empty(),
         "same-owner relation resurrection must retain version checks");
  Expect(Push(store, alice, json::array({Write("kv_relation", "a-edge", Relation("a-edge", "a1", "a2"),
      "upsert", deleted_edge.at("_sync_hash").get<std::string>())})).at("conflicts").empty(),
      "same-owner relation resurrection must accept the exported tombstone hash");

  // An admitted operator deletion must use the same canonical propagation path.
  store.DeleteBlock("a1", {{"reason", "synthetic operator delete"}});
  const auto device_b_after = store.ClientSyncExport(json::object(), alice);
  const auto deleted_block = FindRow(device_b_after, "blocks", "block_id", "a1");
  Expect(deleted_block.at("deleted") == true && deleted_block.size() == 5 &&
      deleted_block.at("_sync_owner_scope") == alice.owner_scope &&
      deleted_block.dump().find("PRIVATE_DELETE_CANARY") == std::string::npos &&
      FindRow(device_b_after, "relations", "relation_id", "a-edge").at("deleted") == true,
      "canonical block deletion must propagate both block and cascaded private edge deletions");
  for (const auto& foreign : {bob, other_plane}) {
    const auto exported = store.ClientSyncExport(json::object(), foreign);
    Expect(!Ids(exported, "blocks", "block_id").contains("a1") &&
        !Ids(exported, "relations", "relation_id").contains("a-edge"),
        "foreign users and planes must not receive a block or cascaded edge tombstone");
    ExpectThrows<Denied>([&] {
      Push(store, foreign, json::array({Write("kv_block", "a1", Block("a1"), "upsert", "stale")}));
    }, "a deleted foreign block ID must remain owned before conflicts");
  }
  Expect(Push(store, alice, json::array({Write("kv_block", "a1", Block("a1"), "upsert", "stale")}))
      .at("accepted_outbox_ids").empty(), "same-owner block resurrection must retain version checks");
  Push(store, alice, json::array({Write("kv_block", "a1", Block("a1"), "upsert",
      deleted_block.at("_sync_hash").get<std::string>())}));
  Expect(!FindRow(store.ClientSyncExport(json::object(), alice), "blocks", "block_id", "a1")
      .value("deleted", false), "a restored block must not appear as a deletion");

  store.DeleteBlock("b1", {{"reason", "synthetic operator delete"}});
  auto foreign_alias = Block("new-alice-alias");
  foreign_alias["knowledge_id"] = "b1";
  ExpectThrows<Denied>([&] {
    Push(store, alice, json::array({Write("kv_block", "new-alice-alias", foreign_alias)}));
  }, "deleting a foreign head must not free its knowledge ID for another subject");
  auto malformed_edge = Relation("foreign-old-edge", "a2", "b1");
  malformed_edge["scope_ids"] = json::array({bob.owner_scope});
  store.WriteRelation(malformed_edge);
  ExpectThrows<Denied>([&] {
    Push(store, alice, json::array({Write("kv_block", "a2", json::object(), "delete")}));
  }, "block-delete admission must inspect stored edges hidden by the Neighbors view");
  Expect(!Read(store, "a2").value("deleted", false),
         "a rejected block deletion must not mutate its admitted owner record");

  store.WriteBlock(Block("unknown-legacy"));
  store.DeleteBlock("unknown-legacy", {{"reason", "synthetic operator delete"}});
  Expect(!Ids(store.ClientSyncExport(json::object(), alice), "blocks", "block_id").contains("unknown-legacy"),
         "operator deletion must not assign uncertain legacy data to a subject");
  store.DeleteRelation("foreign-old-edge", {{"reason", "synthetic operator delete"}});
  Expect(!Ids(store.ClientSyncExport(json::object(), bob), "relations", "relation_id").contains("foreign-old-edge"),
         "a legacy relation without trusted plane ownership must not be auto-indexed");
}
class CommitBatchKeys final : public rocksdb::WriteBatch::Handler {
 public:
  rocksdb::Status PutCF(uint32_t column, const rocksdb::Slice& key,
                       const rocksdb::Slice&) override {
    if (column == 0) puts.insert(key.ToString());
    return rocksdb::Status::OK();
  }
  rocksdb::Status DeleteCF(uint32_t column, const rocksdb::Slice& key) override {
    if (column == 0) deletes.insert(key.ToString());
    return rocksdb::Status::OK();
  }
  std::set<std::string> puts;
  std::set<std::string> deletes;
};

template <typename Visitor>
void VisitCommitBatches(const std::filesystem::path& path, Visitor visit) {
  // Close the writer before opening this second RocksDB handle. The reader
  // needs a stable set of tables while it inspects the actual WAL.
  std::unique_ptr<rocksdb::DB> database;
  Expect(rocksdb::DB::OpenForReadOnly(rocksdb::Options{}, path.string(), &database).ok(),
         "the persistence test must open its own WAL read-only");
  std::unique_ptr<rocksdb::TransactionLogIterator> iterator;
  Expect(database->GetUpdatesSince(0, &iterator).ok(),
         "the persistence test must read its retained WAL");
  for (; iterator->Valid(); iterator->Next()) {
    auto batch = iterator->GetBatch();
    CommitBatchKeys keys;
    Expect(batch.writeBatchPtr->Iterate(&keys).ok(), "the WAL batch must be readable");
    visit(keys);
  }
  Expect(iterator->status().ok(), "the WAL scan must finish without an error");
}

void BlockCommitPersistenceTest() {
  using Keys = naim::knowledge_runtime::KnowledgeStoreKeys;
  using Sequence = naim::knowledge::KnowledgeSequence;
  TemporaryDirectory directory;
  auto block = Block("txn-block");
  block["knowledge_id"] = "txn-object";
  Sequence block_sequence = 0;
  Sequence head_sequence = 0;
  {
    Store store(directory.path());
    store.Open();
    const auto result = store.WriteBlock(block);
    block_sequence = result.at("block_event_sequence").get<Sequence>();
    head_sequence = result.at("head_event_sequence").get<Sequence>();
    Expect(head_sequence == block_sequence + 1 && result.at("event_sequence") == head_sequence,
           "the head event must immediately follow the block event");
  }
  {
    unsigned commits = 0;
    VisitCommitBatches(directory.path(), [&](const CommitBatchKeys& keys) {
      if (!keys.puts.contains("blocks:txn-block")) return;
      ++commits;
      Expect(keys.puts.contains("heads:txn-object") &&
             keys.puts.contains(Keys::EventKey(block_sequence)) &&
             keys.puts.contains(Keys::EventKey(head_sequence)) &&
             keys.puts.contains("meta:event_chain_hash:" + std::to_string(block_sequence)) &&
             keys.puts.contains("meta:event_chain_hash:" + std::to_string(head_sequence)) &&
             keys.puts.contains("meta:latest_event_sequence") &&
             keys.puts.contains("meta:lineage_verified_sequence"),
             "the block, head and both events must share one WAL batch");
    });
    Expect(commits == 1, "the block must have exactly one commit");
  }
  {
    Store reopened(directory.path());
    reopened.Open();
    const auto retry = reopened.WriteBlock(block);
    Expect(retry.value("idempotent", false) && retry.at("event_sequence") == head_sequence,
           "retry after reopening must preserve both events without duplicates");
  }
  naim::knowledge_runtime::RocksDbJsonRepository records(directory.path(), true);
  records.Open();
  const auto created = records.GetJson(Keys::EventKey(head_sequence - 1));
  const auto updated = records.GetJson(Keys::EventKey(head_sequence));
  Expect(created && created->at("type") == "block.created" &&
         created->at("sequence") == head_sequence - 1 &&
         created->at("payload") == json{{"block_id", "txn-block"}, {"knowledge_id", "txn-object"}},
         "reopening must preserve the block event and its payload");
  Expect(updated && updated->at("type") == "head.updated" &&
         updated->at("sequence") == head_sequence &&
         updated->at("payload") ==
             json{{"knowledge_id", "txn-object"}, {"head_block_id", "txn-block"}},
         "reopening must preserve the head event and its payload");
}

void OverlayCommitPersistenceTest() {
  using Keys = naim::knowledge_runtime::KnowledgeStoreKeys;
  using Repository = naim::knowledge_runtime::RocksDbJsonRepository;
  using Sequence = naim::knowledge::KnowledgeSequence;
  TemporaryDirectory directory;
  const json merge{{"plane_id", "txn-plane"}, {"capsule_id", "txn-capsule"}};
  const std::string progress_key = "replica_progress:txn-plane:txn-capsule";
  auto first = Block("txn-first");
  first["knowledge_id"] = "txn-knowledge";
  first["payload"] = {{"links", json::array({{{"block_id", "txn-target"}}})}};
  auto second = Block("txn-second");
  second["knowledge_id"] = "txn-knowledge";
  auto edge = Relation("txn-overlay-edge", "txn-second", "txn-first");
  const auto overlay = [&](json blocks, json relations) {
    auto proposal = merge;
    proposal["proposed_blocks"] = std::move(blocks);
    proposal["proposed_relations"] = std::move(relations);
    return proposal;
  };
  {
    Repository repository(directory.path());
    repository.Open();
    repository.PutJson("heads:txn-broken", {{"created_at_utc", "invalid stored timestamp"}});
  }

  Sequence before = 0;
  Sequence accepted_progress = 0;
  Sequence failed_progress = 0;
  {
    Store store(directory.path());
    store.Open();
    store.WriteBlock(Block("txn-target"));
    accepted_progress = store.WriteOverlay(
        overlay(json::array({first, second}), json::array({edge})))
        .at("overlay_event_seq").get<Sequence>();
    failed_progress = store.WriteOverlay(
        overlay(json::array({Block("txn-rollback"), Block("txn-broken")}), json::array()))
        .at("overlay_event_seq").get<Sequence>();
    before = store.Status("overlay-test").at("latest_event_sequence").get<Sequence>();
    const auto merge_result = store.TriggerReplicaMerge(merge);
    Expect(merge_result.at("status") == "failed" && merge_result.at("accepted") == 3 &&
               merge_result.at("checkpoint").at("overlay_event_seq_to") == accepted_progress,
           "a failed overlay must leave the preceding complete overlay committed");
    Expect(!store.ReadBlock("txn-rollback").contains("block"),
           "a failure after staging a block must roll it back");
    Expect(store.ResolveHead("txn-knowledge").at("head").at("head_block_id") == "txn-second",
           "the last block for a shared knowledge object must supply its head");
  }
  {
    unsigned overlay_commits = 0;
    VisitCommitBatches(directory.path(), [&](const CommitBatchKeys& keys) {
      Expect(!keys.puts.contains("blocks:txn-rollback"),
             "a rolled back block must never reach the WAL");
      if (!keys.puts.contains("blocks:txn-first")) return;
      ++overlay_commits;
      Expect(keys.puts.contains("blocks:txn-second") &&
                 keys.puts.contains("heads:txn-knowledge") &&
                 keys.puts.contains("relations:txn-overlay-edge") &&
                 keys.puts.contains("edges_out:txn-second:related:txn-first:txn-overlay-edge") &&
                 keys.puts.contains(progress_key),
             "both blocks, their head, the relation and progress must share a WAL batch");
      for (Sequence sequence = before + 2; sequence <= before + 6; ++sequence) {
        Expect(keys.puts.contains(Keys::EventKey(sequence)),
               "each of the five overlay events must be in the same WAL batch");
      }
    });
    Expect(overlay_commits == 1, "an overlay must have exactly one commit");
  }
  {
    Repository repository(directory.path());
    repository.Open();
    Expect(repository.GetJson(progress_key) == json(accepted_progress),
           "failed overlay progress must remain at the preceding commit");
    const auto view = repository.CreateReadView();
    const auto metadata = view->GetIndexJson("meta:index_links").value();
    const auto source_key = metadata.at("active_generation").get<std::string>() +
        ":source:" + naim::ComputeSha256Hex("txn-knowledge");
    Expect(!view->GetIndexJson(source_key),
           "a replacement must remove the index written by an earlier block in the same overlay");
    rocksdb::WriteBatch repair;
    repair.Delete("heads:txn-broken");
    repository.Write(repair, "repair synthetic broken head");
  }
  {
    Store reopened(directory.path());
    reopened.Open();
    const auto retry = reopened.TriggerReplicaMerge(merge);
    Expect(retry.at("status") == "completed" && retry.at("accepted") == 2 &&
               retry.at("checkpoint").at("overlay_event_seq_to") == failed_progress &&
               reopened.ReadBlock("txn-rollback").contains("block"),
           "retry must apply only the uncommitted overlay");
    const auto repeated = reopened.TriggerReplicaMerge(merge);
    Expect(repeated.at("status") == "completed" && repeated.at("accepted") == 0,
           "a committed overlay must not be written again");
  }
}

void CheckRelationCommitBatches(const std::filesystem::path& path, const Access& access) {
  const auto index = "client-sync-relations:" +
      naim::ComputeSha256Hex(access.plane_id + ":" + access.owner_scope) + ":txn-edge";
  unsigned commits = 0;
  VisitCommitBatches(path, [&](const CommitBatchKeys& keys) {
    Expect(!keys.puts.contains("tombstones:relations:txn-edge"),
           "a typed relation replacement must not commit an intermediate deletion");
    if (!keys.puts.contains("relations:txn-edge")) return;
    ++commits;
    Expect(keys.puts.contains(index) &&
        keys.puts.contains("client-sync-relation-ownership:txn-edge") &&
        keys.puts.contains("meta:latest_event_sequence"),
        "canonical relation, sync index, trusted owner and event must share one WAL batch");
    if (commits == 2) {
      Expect(keys.deletes.contains("edges_out:txn-a:related:txn-b:txn-edge") &&
          keys.deletes.contains("edges_in:txn-b:related:txn-a:txn-edge") &&
          keys.puts.contains("edges_out:txn-a:related:txn-c:txn-edge") &&
          keys.puts.contains("edges_in:txn-c:related:txn-a:txn-edge"),
          "relation replacement must remove old endpoints and store new endpoints in the same batch");
    }
  });
  Expect(commits == 2,
         "the real WAL must contain exactly the created and replaced relation commits");
}

void RelationCommitPersistenceTest() {
  TemporaryDirectory directory;
  Access alice{"plane-one", "external_subject:stable-service:alice", {}, true, true, true};
  {
    Store store(directory.path());
    store.Open();
    Push(store, alice, json::array({Write("kv_block", "txn-a", Block("txn-a")),
        Write("kv_block", "txn-b", Block("txn-b")), Write("kv_block", "txn-c", Block("txn-c")),
        Write("kv_relation", "txn-edge", Relation("txn-edge", "txn-a", "txn-b"))}));
    const auto edge = FindRow(store.ClientSyncExport(json::object(), alice),
        "relations", "relation_id", "txn-edge");
    Push(store, alice, json::array({Write("kv_relation", "txn-edge", Relation("txn-edge", "txn-a", "txn-c"),
        "upsert", edge.at("_sync_hash").get<std::string>())}));
  }
  CheckRelationCommitBatches(directory.path(), alice);
  {
    Store reopened(directory.path());
    reopened.Open();
    const auto page = reopened.ClientSyncExport(json::object(), alice);
    Expect(FindRow(page, "relations", "relation_id", "txn-edge").at("to_block_id") == "txn-c",
           "a reopened store must retain the updated relation and export index");
    Expect(reopened.Neighbors("txn-b").at("neighbors").empty(),
           "a reopened store must not retain the old endpoint index");
    reopened.DeleteRelation("txn-edge", {{"reason", "synthetic operator delete after reopen"}});
  }
  {
    Store reopened(directory.path());
    reopened.Open();
    const auto tombstone = FindRow(reopened.ClientSyncExport(json::object(), alice),
        "relations", "relation_id", "txn-edge");
    Expect(tombstone.value("deleted", false) && tombstone.size() == 5 &&
               tombstone.at("_sync_owner_scope") == alice.owner_scope,
           "a reopened operator deletion must retain trusted ownership and reach a second device");
    auto bob = alice;
    bob.owner_scope = "external_subject:stable-service:bob";
    Expect(!Ids(reopened.ClientSyncExport(json::object(), bob), "relations", "relation_id").contains("txn-edge"),
           "recovery must not expose the private relation deletion to another subject");
  }
}
}  // namespace

void SkillDataStaysInPlaneTest() {
  TemporaryDirectory directory;
  Store store(directory.path());
  store.Open();
  Access alice{"plane-one", "external_subject:stable-service:alice", {}, true, true, true};
  auto data = Block("skill-data-alice", "SKILL_DATA_CANARY");
  data["type"] = "skill_data";
  data["owner_plane_id"] = "plane-one";
  data["scope_ids"] = json::array({alice.owner_scope});
  store.WriteBlock(data);
  Push(store, alice, json::array({Write("kv_block", "alice-note", Block("alice-note"))}));
  const auto exported = store.ClientSyncExport(json::object(), alice);
  Expect(Ids(exported, "blocks", "block_id") == std::set<std::string>{"alice-note"} &&
             exported.dump().find("SKILL_DATA_CANARY") == std::string::npos,
         "subject client sync must not export skill data of the subject");
  ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
      [&] {
        Push(store, alice,
             json::array({Write("kv_block", "skill-data-alice", Block("skill-data-alice", "x"))}));
      },
      "subject client sync must not change skill data");
  auto typed = Block("new-skill-data", "x");
  typed["type"] = "skill_data";
  ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
      [&] { Push(store, alice, json::array({Write("kv_block", "new-skill-data", typed)})); },
      "subject client sync must not create skill data");
  ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
      [&] {
        Push(store, alice,
             json::array({Write("kv_block", "skill-data-alice", json::object(), "delete")}));
      },
      "subject client sync must not delete skill data");
  Expect(Read(store, "skill-data-alice").at("body") == "SKILL_DATA_CANARY",
         "skill data stays unchanged");
}

int knowledge_client_sync_access_tests() {
  const naim::knowledge::ClientSyncAccessCodec codec;
  const Access wire_context{"plane-a", "external_subject:account:alice", {"kb-2", "kb-1"},
                            true, true, false};
  const std::string expected_wire =
      R"({"may_delete":false,"may_read":true,"may_write":true,"owner_scope":"external_subject:account:alice","plane_id":"plane-a","selected_knowledge_ids":["kb-2","kb-1"]})";
  Expect(codec.Serialize(wire_context).dump() == expected_wire,
         "authenticated context bytes must retain cursor and header identity");
  Expect(codec.Serialize(codec.FromAuthenticatedJson(json::parse(expected_wire))).dump() == expected_wire,
         "authenticated context roundtrip must preserve field and selected-ID order");
  const json identity{{"plane_name", "plane-a"}, {"service_account_id", "account"},
                      {"subject_handle", "external_subject:account:alice"}};
  Expect(codec.SyncIdentity(wire_context) == identity,
         "remote identity must use the stable account rather than a credential value");
  for (const auto* malformed : {"external_subject:account", "external_subject::alice",
                                "external_subject:account:"}) {
    auto invalid_context = wire_context;
    invalid_context.owner_scope = malformed;
    ExpectThrows<std::invalid_argument>([&] { codec.SyncIdentity(invalid_context); },
        "an incomplete account identity must fail before a runtime mutation");
  }
  json request{{"protocol_version", 2}, {"expected_sync_identity", identity}};
  codec.ValidateExpectedSyncIdentity(request, wire_context);
  for (const auto* field : {"plane_name", "service_account_id", "subject_handle"}) {
    auto changed = request;
    changed["expected_sync_identity"][field] = "another-namespace";
    ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
        [&] { codec.ValidateExpectedSyncIdentity(changed, wire_context); },
        "a changed plane, account or subject must reject the complete request");
  }
  auto extra_identity = request;
  extra_identity["expected_sync_identity"]["untrusted"] = "extra";
  ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
      [&] { codec.ValidateExpectedSyncIdentity(extra_identity, wire_context); },
      "remote identity must match exactly without extra fields");
  ExpectThrows<naim::knowledge::ClientSyncAccessDenied>(
      [&] { codec.ValidateExpectedSyncIdentity({{"protocol_version", 2}}, wire_context); },
      "a missing remote identity must not admit an old queued write");
  for (const auto& unsupported : json::array({json::object(),
           json{{"protocol_version", 1}, {"expected_sync_identity", identity}},
           json{{"protocol_version", 2.0}, {"expected_sync_identity", identity}}})) {
    ExpectThrows<std::invalid_argument>(
        [&] { codec.ValidateExpectedSyncIdentity(unsupported, wire_context); },
        "invalid private protocol versions must fail before admission");
  }
  auto invalid_wire = json::parse(expected_wire);
  invalid_wire["caller_role"] = "admin";
  ExpectThrows<std::invalid_argument>([&] { codec.FromAuthenticatedJson(invalid_wire); },
                                     "an extra context field must remain rejected");
  invalid_wire = json::parse(expected_wire);
  invalid_wire["selected_knowledge_ids"] = json::array({3});
  ExpectThrows<nlohmann::json::exception>([&] { codec.FromAuthenticatedJson(invalid_wire); },
                                         "typed array failure must retain its exception contract");
  DeletedSubjectDataStaysClosedTest();
  BadWriteKeepsTheBatchResultTest();
  DefaultKnowledgeIdHasAnOwnerTest();
  TwoTenantIsolationTest();
  CursorAndConflictTest();
  DeletionPropagationTest();
  BlockCommitPersistenceTest();
  OverlayCommitPersistenceTest();
  RelationCommitPersistenceTest();
  SkillDataStaysInPlaneTest();
  return 0;
}

int knowledge_client_sync_version_tests() {
  RelationMetadataVersionTest();
  return 0;
}
