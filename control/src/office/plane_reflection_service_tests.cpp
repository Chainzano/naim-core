#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/office/plane_reflection_knowledge_transport.h"
#include "naim/control/office/plane_reflection_service.h"
#include "plane_tools_test_support.h"

namespace {

using nlohmann::json;
using naim::controller::PlaneReflectionService;
using plane_tools_test::Expect;
using plane_tools_test::World;

// A Knowledge Vault that answers by path and keeps the requests.
class FakeVault final : public naim::controller::PlaneReflectionKnowledgeTransport {
 public:
  HttpResponse Send(const std::string&, const naim::DesiredState&, const std::string& method,
                    const std::string& path, const json& body,
                    const std::map<std::string, std::string>& query) const override {
    requests.push_back({{"method", method}, {"path", path}, {"body", body}, {"query", query}});
    HttpResponse response;
    const auto answer = answers.find(method + " " + path);
    response.status_code = answer == answers.end() ? 404 : 200;
    response.body = answer == answers.end() ? R"({"error":"not_found"})" : answer->second.dump();
    return response;
  }

  std::map<std::string, json> answers;
  mutable std::vector<json> requests;
};

json Block(const std::string& id, const std::string& owner, const json& payload = json::object()) {
  return {{"status", "ok"},
          {"block",
           {{"block_id", id},
            {"knowledge_id", "k-" + id},
            {"owner_plane_id", owner},
            {"title", "Title " + id},
            {"type", "note"},
            {"body", std::string(5000, 'x')},
            {"scope_ids", json::array()},
            {"payload", payload}}}};
}

naim::DesiredState KnowledgePlane() {
  naim::DesiredState state;
  state.plane_name = "kv-plane";
  state.knowledge = naim::KnowledgeSettings{};
  state.knowledge->enabled = true;
  state.knowledge->selected_knowledge_ids = {"k-shared"};
  return state;
}

// The knowledge tools change only relations and catalog hints, and only of
// the records that the plane sees.
void KnowledgeTools() {
  FakeVault vault;
  const PlaneReflectionService service(vault);
  const auto state = KnowledgePlane();
  vault.answers["POST /v1/structure-scan"] = {
      {"items", json::array({{{"block_id", "a"}, {"relations", 0}, {"cataloged", false}},
                             {{"block_id", "b"}, {"relations", 2}, {"cataloged", true}}})},
      {"next", "heads:b"},
      {"done", false}};
  auto result = service.Run("", state, "naim_knowledge_scan", {{"limit", 500}});
  Expect(result.at("without_relations") == 1 && result.at("without_catalog") == 1 &&
             result.at("next") == "heads:b" && result.at("done") == false,
         "the scan summary is wrong: " + result.dump());
  const auto& scan = vault.requests.back().at("body");
  Expect(scan.at("plane_id") == "kv-plane" && scan.at("limit") == 50 &&
             scan.at("selected_knowledge_ids") == json::array({"k-shared"}) &&
             !scan.contains("after"),
         "the scan request is wrong: " + scan.dump());

  vault.answers["GET /v1/blocks/a"] = Block("a", "kv-plane");
  vault.answers["GET /v1/blocks/b"] = Block("b", "kv-plane");
  vault.answers["GET /v1/blocks/other"] = Block("other", "other-plane");
  vault.answers["GET /v1/blocks/secret"] = Block("secret", "kv-plane", {{"visibility", "private"}});
  vault.answers["GET /v1/blocks/a/neighbors"] = {
      {"neighbors", json::array({{{"relation_id", "r-1"}, {"type", "related"},
                                  {"from_block_id", "a"}, {"to_block_id", "b"}}})}};
  result = service.Run("", state, "naim_knowledge_read", {{"block_id", "a"}});
  Expect(result.at("ok") == true && result.at("body").get<std::string>().size() == 3000 &&
             result.at("body_clipped") == true && result.at("relations").size() == 1,
         "the read is wrong: " + result.dump());
  // The runtime filters the relations to the blocks of the plane.
  const auto& neighbors = vault.requests.back();
  Expect(neighbors.at("path") == "/v1/blocks/a/neighbors" &&
             neighbors.at("query").at("plane_id") == "kv-plane" &&
             neighbors.at("query").contains("selected_knowledge_ids"),
         "the relations are not read for the plane: " + neighbors.dump());
  for (const auto* id : {"other", "secret", "../a", "..", "."}) {
    Expect(service.Run("", state, "naim_knowledge_read", {{"block_id", id}}).at("error") ==
               "not_found",
           std::string("a record outside the plane was read: ") + id);
  }

  // An existing relation is not written again; a new one is.
  const auto writes = [&] {
    int count = 0;
    for (const auto& request : vault.requests) {
      if (request.at("method") == "POST" && request.at("path") != "/v1/structure-scan" &&
          request.at("path") != "/v1/search") {
        ++count;
      }
    }
    return count;
  };
  vault.answers["GET /v1/blocks/b/neighbors"] = vault.answers["GET /v1/blocks/a/neighbors"];
  result = service.Run("", state, "naim_knowledge_link",
                       {{"from_block_id", "b"}, {"to_block_id", "a"}, {"type", "related"}});
  Expect(result.at("status") == "exists", "a relation that exists was written again");
  vault.answers["POST /v1/relations"] = {{"relation", {{"relation_id", "r-2"}}}};
  const auto before = writes();
  result = service.Run("", state, "naim_knowledge_link",
                       {{"from_block_id", "a"}, {"to_block_id", "b"}, {"type", "part_of"}});
  Expect(result.at("status") == "created" && writes() == before + 1,
         "a new relation was not written: " + result.dump());
  const auto& relation = vault.requests.back().at("body");
  Expect(relation.at("created_by") == "office-reflection:kv-plane" &&
             relation.at("confidence") == 0.8,
         "the relation has no reflection author: " + relation.dump());
  for (const auto& bad : {json{{"from_block_id", "a"}, {"to_block_id", "a"}},
                          json{{"from_block_id", "a"}, {"to_block_id", "b"}, {"type", "Bad Type"}},
                          json{{"from_block_id", "a"}, {"to_block_id", "other"}}}) {
    const auto refused = service.Run("", state, "naim_knowledge_link", bad);
    Expect(refused.at("ok") == false, "a bad relation was accepted: " + bad.dump());
  }
  Expect(writes() == before + 1, "a refused relation reached the vault");

  vault.answers["POST /v1/catalog"] = {{"status", "stored"}};
  result = service.Run("", state, "naim_knowledge_index",
                       {{"block_id", "a"}, {"hints", {"office", "reflection"}}});
  const auto& catalog = vault.requests.back().at("body");
  Expect(result.at("object_id") == "reflection:kv-plane:k-a" && catalog.at("knowledge_id") == "k-a" &&
             catalog.at("origin") == "office-reflection" && catalog.at("plane_id") == "kv-plane",
         "the catalog entry is wrong: " + catalog.dump());
  Expect(service.Run("", state, "naim_knowledge_index",
                     {{"block_id", "a"}, {"hints", json::array({std::string(65, 'h')})}})
                 .at("ok") == false,
         "a long hint was accepted");

  auto disabled = state;
  disabled.knowledge->enabled = false;
  Expect(service.Run("", disabled, "naim_knowledge_scan", json::object()).at("error") ==
             "knowledge_disabled",
         "a plane without a vault was scanned");
  bool unknown = false;
  try {
    service.Run("", state, "naim_knowledge_delete", json::object());
  } catch (const std::invalid_argument&) {
    unknown = true;
  }
  Expect(unknown, "an unknown tool was accepted");
}

// The skill tools read the skills, their runs and code; a fix is a background
// job only for a skill that a model of the plane made.
void SkillTools() {
  World world("reflection", true, true);
  FakeVault vault;
  const PlaneReflectionService service(vault);
  naim::ControllerStore store(world.db_path);
  store.Initialize();
  naim::SkillCallRecord failed;
  failed.id = "call-1";
  failed.plane_name = "tools-plane";
  failed.owner_kind = "user";
  failed.skill_id = "kv-count";
  failed.version = 1;
  failed.status = "failed";
  failed.result_json = json{{"error", "skill_error"}, {"message", "division by zero"}}.dump();
  store.InsertSkillCall(failed);

  // A program skill that a model of this plane made.
  const auto factory = plane_tools_test::MakeFactory();
  factory.CreateSkill(world.db_path, json{{"id", "made-fix"}, {"name", "made-fix name"}});
  auto version = plane_tools_test::ProgramVersion("Skill", {"read"});
  version["author"] = {{"createdIn", "reply"}, {"plane", "tools-plane"}};
  factory.CreateVersion(world.db_path, "made-fix", version);
  factory.ApproveVersion(world.db_path, "made-fix", 1);
  auto state = *store.LoadDesiredState("tools-plane");
  state.skills->factory_skill_ids.push_back("made-fix");
  store.ReplaceDesiredState(state);
  state = *store.LoadDesiredState("tools-plane");

  auto result = service.Run(world.db_path, state, "naim_skill_list", json::object());
  json kv;
  json made;
  for (const auto& skill : result.at("skills")) {
    if (skill.at("skill_id") == "kv-count") kv = skill;
    if (skill.at("skill_id") == "made-fix") made = skill;
  }
  Expect(kv.at("runs").at("failed") == 1 &&
             kv.at("runs").at("last_error") == "skill_error: division by zero" &&
             kv.at("changeable") == false && kv.contains("change_problem"),
         "the operator skill is listed wrong: " + kv.dump());
  Expect(made.at("changeable") == true && made.at("kind") == "program",
         "the model skill is not changeable: " + made.dump());

  result = service.Run(world.db_path, state, "naim_skill_inspect", {{"skill_id", "kv-count"}});
  Expect(result.at("skill").at("files").is_array() && !result.at("skill").at("files").empty() &&
             result.at("recent_runs").at(0).at("error") == "skill_error: division by zero",
         "the inspection has no code or runs: " + result.dump().substr(0, 600));
  Expect(service.Run(world.db_path, state, "naim_skill_inspect", {{"skill_id", "nope"}})
                 .at("error") == "not_found",
         "a skill outside the plane was inspected");

  result = service.Run(world.db_path, state, "naim_skill_fix",
                       {{"skill_id", "kv-count"}, {"findings", "x"}, {"change", "y"}});
  Expect(result.at("error") == "not_allowed", "an operator skill got a fix job");
  result = service.Run(world.db_path, state, "naim_skill_fix",
                       {{"skill_id", "made-fix"}, {"findings", "It fails on empty input."},
                        {"change", "Return 0 for empty input."}});
  Expect(result.at("ok") == true && result.at("status") == "queued",
         "the model skill got no fix job: " + result.dump());
  const auto job_id = result.at("job_id").get<std::string>();
  const auto job = store.LoadSkillAuthoringJob(job_id);
  Expect(job && job->owner_kind == PlaneReflectionService::JobOwner("tools-plane") &&
             job->skill_id == "made-fix" &&
             job->task.find("Return 0 for empty input.") != std::string::npos,
         "the fix job is wrong");
  result = service.Run(world.db_path, state, "naim_skill_job", {{"job_id", job_id}});
  Expect(result.at("done") == false && result.at("job").at("status") == "queued",
         "the open job is reported as done: " + result.dump());
  Expect(service.Run(world.db_path, state, "naim_skill_job", {{"job_id", "other"}})
                 .at("error") == "not_found",
         "a job of another owner was read");
}

// The route answers only POST {tool, arguments} of a known plane.
void Route() {
  const auto db_path =
      (std::filesystem::temp_directory_path() / "naim-plane-reflection-tests.sqlite").string();
  std::filesystem::remove(db_path);
  FakeVault vault;
  const PlaneReflectionService service(vault);
  HttpRequest request;
  request.method = "GET";
  Expect(service.Handle(db_path, "alpha", request).status_code == 405, "GET was accepted");
  request.method = "POST";
  request.body = R"({"arguments":{}})";
  Expect(service.Handle(db_path, "alpha", request).status_code == 400,
         "a body without a tool was accepted");
  request.body = R"({"tool":"naim_skill_list","arguments":{}})";
  Expect(service.Handle(db_path, "alpha", request).status_code == 404,
         "an unknown plane was accepted");
  std::filesystem::remove(db_path);
}

}  // namespace

int plane_reflection_service_tests() {
  KnowledgeTools();
  SkillTools();
  Route();
  std::cout << "Plane reflection service: knowledge tools, skill tools and the route passed\n";
  return 0;
}
