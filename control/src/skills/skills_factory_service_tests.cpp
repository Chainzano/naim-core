#include <chrono>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/control/plane/plane_mutation_service.h"
#include "naim/control/skills/built_in_skill_seed.h"
#include "naim/control/skills/code_agent_common_skills.h"
#include "naim/control/skills/skill_version_input.h"
#include "naim/control/skills/skills_factory_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"

namespace fs = std::filesystem;

namespace {

using nlohmann::json;
using naim::controller::SkillsFactoryService;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

template <typename Exception, typename Function>
void ExpectThrows(Function function, const std::string& message) {
  try {
    function();
  } catch (const Exception&) {
    return;
  }
  throw std::runtime_error("expected an exception: " + message);
}

naim::DesiredState BuildDesiredState(const std::string& plane_name,
                                     const std::vector<std::string>& factory_skill_ids = {}) {
  json value{
      {"version", 2},
      {"plane_name", plane_name},
      {"plane_mode", "llm"},
      {"model",
       {
           {"source", {{"type", "local"}, {"path", "/models/qwen"}}},
           {"materialization", {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
           {"served_model_name", plane_name + "-model"},
       }},
      {"runtime", {{"engine", "llama.cpp"}, {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"skills", {{"enabled", true}, {"factory_skill_ids", factory_skill_ids}}},
      {"app", {{"enabled", false}}},
  };
  naim::DesiredStateV2Validator::ValidateOrThrow(value);
  return naim::DesiredStateV2Renderer::Render(value);
}

// A plane was saved by a caller that held the mutex of the skills factory.
bool factory_was_locked = false;

naim::controller::PlaneMutationService MakeMutationService() {
  naim::controller::PlaneMutationService::Deps deps;
  deps.apply_desired_state = [](std::ostream&, const std::string& db_path,
                                const naim::DesiredState& desired_state, const std::string&,
                                const std::string&, std::optional<int>) {
    // The controller writes the built-in skills in this step. A caller that holds
    // the mutex of the factory can stop a save that waits for it with its plane lock.
    std::thread([] {
      const std::unique_lock lock(naim::controller::SkillsFactoryWriteMutex(), std::try_to_lock);
      factory_was_locked = factory_was_locked || !lock.owns_lock();
    }).join();
    naim::ControllerStore store(db_path);
    store.Initialize();
    store.ReplaceDesiredState(desired_state);
    return 0;
  };
  deps.make_plane_service = [](const std::string&) -> naim::controller::PlaneService {
    throw std::runtime_error("plane service should not be used in skills tests");
  };
  deps.enable_runtime_sync_after_apply = false;
  return naim::controller::PlaneMutationService(std::move(deps),
                                                naim::test::kDefaultSettings.control.node_names);
}

// A skill runner for tests. It records each request and answers with the
// configured results.
struct FakeRunner {
  bool check_passes = true;
  bool tests_pass = true;
  bool unavailable = false;
  // The tests fail for chains that end with one of these skills.
  std::set<std::string> failing_skills;
  std::vector<std::pair<std::string, json>> requests;
};

SkillsFactoryService MakeService(const std::shared_ptr<FakeRunner>& runner,
                                 std::vector<std::string>* review_planes = nullptr) {
  return SkillsFactoryService(
      MakeMutationService(),
      [](const std::string&, const std::string&, const std::string& fallback) {
        return fallback;
      },
      naim::test::kDefaultSettings.control.node_names,
      [runner](const std::string& action, const json& request) {
        if (runner->unavailable) {
          throw naim::controller::SkillRunnerUnavailable("runner is down");
        }
        runner->requests.emplace_back(action, request);
        if (action == "check") {
          return runner->check_passes
                     ? json{{"passed", true}, {"problems", json::array()}}
                     : json{{"passed", false},
                            {"problems",
                             json::array({{{"check", "imports"},
                                           {"path", "skill.py"},
                                           {"line", 1},
                                           {"message", "The module os is not allowed"}}})}};
        }
        const bool passed =
            runner->tests_pass &&
            !runner->failing_skills.contains(
                request.at("chain").back().at("skillId").get<std::string>());
        return json{{"passed", passed}, {"total", 2}, {"failed", passed ? 0 : 1},
                    {"skipped", 0}, {"report", "test report"}};
      },
      [runner, review_planes](const std::string&, const std::string& plane) {
        if (review_planes != nullptr) review_planes->push_back(plane);
        return [runner, plane](const std::string& action, const json&) {
          runner->requests.emplace_back(plane + ":" + action, json::object());
          return action == "check" ? json{{"passed", true}, {"problems", json::array()}}
                                   : json{{"passed", true}, {"total", 1}, {"failed", 0},
                                          {"skipped", 0}, {"report", "plane report"}};
        };
      });
}

std::string Base64(const std::string& text) {
  return naim::EncodeBytesBase64(std::vector<unsigned char>(text.begin(), text.end()));
}

const char* kUsage =
    "## Когда применять\nДля отчёта по таблице.\n## Аргументы\ngrantId, path.\n"
    "## Результат\nИтог.\n## Ограничения\nТолько CSV.\n";

json ProgramVersion(const std::string& class_name, const std::vector<std::string>& effects,
                    const std::optional<std::pair<std::string, int>>& extends = std::nullopt,
                    const std::vector<std::string>& ctx_groups = {"files"}) {
  json payload{
      {"kind", "program"},
      {"usage", kUsage},
      {"entrypoint", "skill:" + class_name},
      {"inputSchema", {{"type", "object"}}},
      {"outputSchema", {{"type", "object"}}},
      {"effects", effects},
      {"ctxGroups", ctx_groups},
      {"package",
       {{"files",
         {{{"path", "skill.py"}, {"contentBase64", Base64("class " + class_name + ": pass\n")}},
          {{"path", "tests/test_skill.py"}, {"contentBase64", Base64("import unittest\n")}}}}}},
      {"author", {{"model", "inkling-2-mini"}, {"createdIn", "background"}}},
  };
  if (extends) payload["extends"] = {{"skillId", extends->first}, {"version", extends->second}};
  return payload;
}

json Instructions(const std::string& usage) {
  return json{{"kind", "instructions"}, {"usage", usage}};
}

struct Fixture {
  explicit Fixture(const std::string& name) {
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    root = fs::temp_directory_path() / (name + "-" + std::to_string(suffix));
    fs::create_directories(root);
    db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
  }
  ~Fixture() {
    std::error_code error;
    fs::remove_all(root, error);
  }
  fs::path root;
  std::string db_path;
};

void CreateSkill(const SkillsFactoryService& service, const std::string& db_path,
                 const std::string& id) {
  service.CreateSkill(db_path, json{{"id", id}, {"name", id + " name"}, {"group_path", "data"}});
}

void TestBuiltInSkills() {
  Fixture fixture("skills-factory-builtins");
  auto runner = std::make_shared<FakeRunner>();
  const auto service = MakeService(runner);
  const auto list = service.BuildListPayload(fixture.db_path);
  int built_in = 0;
  for (const auto& skill : list.at("skills")) {
    if (skill.at("id") == "naim-mcp" ||
        skill.at("id").get<std::string>().starts_with("code-agent-") ||
        skill.at("id").get<std::string>().starts_with("knowledge-vault-replica-")) {
      ++built_in;
      Expect(skill.at("kind") == "instructions" && skill.at("current_version") == 1 &&
                 skill.at("review_status") == "approved",
             "built-in skills are approved instructions versions");
    }
  }
  Expect(built_in >= 19, "all built-in skills are seeded");

  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  const auto id = std::string(naim::controller::CodeAgentCommonSkillDefinitions()[0].id);
  // An operator version stays current while the built-in text is the same.
  service.CreateVersion(fixture.db_path, id, Instructions("operator text"));
  service.ApproveVersion(fixture.db_path, id, 2);
  naim::controller::EnsureCodeAgentCommonSkillRecords(store);
  Expect(store.LoadSkillsFactorySkill(id)->current_version == 2 &&
             store.LoadSkillVersions(id).size() == 2,
         "the seed keeps an operator version while the built-in text is unchanged");
  // A changed built-in text adds a seed version.
  naim::controller::EnsureBuiltInInstructionsSkills(store, {{id, "name", "", "new text"}});
  const auto changed = store.LoadSkillsFactorySkill(id);
  Expect(changed->current_version == 3 && store.LoadSkillVersion(id, 3)->usage == "new text",
         "a changed built-in text adds an approved seed version");
  std::cout << "ok: skills-factory-built-in-seed" << '\n';
}

void TestInstructionsVersions() {
  Fixture fixture("skills-factory-instructions");
  auto runner = std::make_shared<FakeRunner>();
  const auto service = MakeService(runner);
  CreateSkill(service, fixture.db_path, "demoapp-markets");
  ExpectThrows<SkillsFactoryService::Conflict>(
      [&] { CreateSkill(service, fixture.db_path, "demoapp-markets"); }, "duplicate skill ID");
  ExpectThrows<std::invalid_argument>(
      [&] { service.CreateSkill(fixture.db_path, json{{"id", "Bad_ID"}, {"name", "x"}}); },
      "invalid skill ID");
  ExpectThrows<std::invalid_argument>(
      [&] {
        service.CreateSkill(fixture.db_path,
                            json{{"id", "x"}, {"name", "x"}, {"content", "old field"}});
      },
      "old content fields are refused");

  const auto draft =
      service.CreateVersion(fixture.db_path, "demoapp-markets", Instructions("# Markets\nUse data."));
  Expect(draft.at("version") == 1 && draft.at("review").at("status") == "draft" &&
             !draft.contains("matchTerms") && !draft.contains("package"),
         "an instructions draft has only its usage and no package");
  auto skill = service.BuildSkillPayload(fixture.db_path, "demoapp-markets");
  Expect(skill.at("current_version") == 0 && skill.at("versions").size() == 1,
         "a draft is not current");
  const auto approved = service.ApproveVersion(fixture.db_path, "demoapp-markets", 1);
  Expect(approved.at("review").at("status") == "approved" && runner->requests.empty(),
         "instructions versions need no skill runner");
  skill = service.BuildSkillPayload(fixture.db_path, "demoapp-markets");
  Expect(skill.at("current_version") == 1 && skill.at("usage_summary") == "Markets" &&
             skill.at("kind") == "instructions",
         "approval moves the current version");
  ExpectThrows<SkillsFactoryService::Conflict>(
      [&] { service.ApproveVersion(fixture.db_path, "demoapp-markets", 1); },
      "an approved version cannot be approved again");
  ExpectThrows<std::invalid_argument>(
      [&] {
        service.CreateVersion(fixture.db_path, "demoapp-markets",
                              json{{"kind", "instructions"}, {"usage", "x"}, {"effects", {}}});
      },
      "instructions versions have no program fields");
  ExpectThrows<std::invalid_argument>(
      [&] {
        service.CreateVersion(fixture.db_path, "demoapp-markets",
                              ProgramVersion("MarketsSkill", {"read"}));
      },
      "the versions of a skill keep its kind");
  service.UpdateSkill(fixture.db_path, "demoapp-markets", json{{"name", "Markets"}, {"internal", true}});
  ExpectThrows<std::invalid_argument>(
      [&] { service.UpdateSkill(fixture.db_path, "demoapp-markets", json{{"usage", "x"}}); },
      "content changes need a version");
  std::cout << "ok: skills-factory-instructions-versions" << '\n';
}

void TestProgramValidation() {
  Fixture fixture("skills-factory-validation");
  auto runner = std::make_shared<FakeRunner>();
  const auto service = MakeService(runner);
  CreateSkill(service, fixture.db_path, "csv-report");
  const auto refused = [&](json payload, const std::string& message) {
    ExpectThrows<std::invalid_argument>(
        [&] { service.CreateVersion(fixture.db_path, "csv-report", payload); }, message);
  };
  auto payload = ProgramVersion("CsvReportSkill", {"read"});
  auto no_sections = payload;
  no_sections["usage"] = "## Когда применять\nx\n";
  refused(no_sections, "usage needs four sections");
  auto english = payload;
  english["usage"] = "## When to use\nx\n## Arguments\nx\n## Result\nx\n## Limits\nx\n";
  service.CreateVersion(fixture.db_path, "csv-report", english);
  auto effects = payload;
  effects["effects"] = {"read", "teleport"};
  refused(effects, "unknown effect");
  effects["effects"] = {"none", "read"};
  refused(effects, "none with other effects");
  auto limits = payload;
  limits["limits"] = {{"timeout_ms", 60000}};
  refused(limits, "a limit above the plane maximum");
  auto path = payload;
  path["package"]["files"][1]["path"] = "../escape.py";
  refused(path, "a package path outside the package");
  auto base64 = payload;
  base64["package"]["files"][0]["contentBase64"] = "%%%";
  refused(base64, "invalid base64 content");
  auto entrypoint = payload;
  entrypoint["entrypoint"] = "missing:CsvReportSkill";
  refused(entrypoint, "the entrypoint module must be in the package");
  auto schema = payload;
  schema["inputSchema"] = {{"type", "array"}};
  refused(schema, "the input schema is an object schema");
  for (const auto* name : {"inputSchema", "outputSchema"}) {
    auto external = payload;
    external[name]["properties"]["value"]["$ref"] = "urn:naim:test:unregistered";
    refused(external, "skill schemas must use local references");
  }
  auto runtime = payload;
  runtime["runtime"] = {{"python", "2.7"}};
  refused(runtime, "the runtime is fixed by the platform");
  auto author = payload;
  author["author"]["createdIn"] = "cascade";
  refused(author, "cascade versions come only from the controller");
  auto no_groups = payload;
  no_groups.erase("ctxGroups");
  refused(no_groups, "a program version declares ctxGroups");
  for (const auto& groups : {json::array({"disk"}), json::array({"files", "files"}), json("files")}) {
    auto wrong = payload;
    wrong["ctxGroups"] = groups;
    refused(wrong, "ctxGroups are unique files, devices, ui, knowledge or http");
  }

  // egress: the public GET templates of a program with ctx.http.
  const json weather{{"method", "GET"},
                     {"url", "https://wttr.in/{place}?format=j1"},
                     {"args", {{"place", {{"maxChars", 100}}}}}};
  auto web = ProgramVersion("CsvReportSkill", {"network"}, std::nullopt, {"http"});
  refused(web, "a program in the http group declares egress");
  auto declared = web;
  declared["egress"] = json::array({weather});
  auto no_network = declared;
  no_network["effects"] = {"read"};
  refused(no_network, "egress needs the effect network");
  auto no_http = payload;
  no_http["egress"] = json::array({weather});
  refused(no_http, "egress needs the ctx group http");
  for (const auto& url :
       {"http://wttr.in/{place}", "https://wttr.in/x{place}", "https://WTTR.in/{place}",
        "https://user@wttr.in/{place}", "https://wttr.in/{place}#top",
        "https://wttr.in/{place}/{place}", "https://wttr.in/{other}", "https://{place}.in/",
        "https://wttr.in/{place}?q={place2}", "https://wttr.in/{Place}"}) {
    auto wrong = declared;
    wrong["egress"][0]["url"] = url;
    refused(wrong, std::string("an invalid egress URL is refused: ") + url);
  }
  for (const auto& args : {json::object(), json{{"place", {{"maxChars", 0}}}},
                           json{{"place", {{"maxChars", 201}}}},
                           json{{"place", {{"maxChars", 10}}}, {"extra", {{"maxChars", 10}}}}}) {
    auto wrong = declared;
    wrong["egress"][0]["args"] = args;
    refused(wrong, "the egress args name the places with maxChars 1 to 200");
  }
  auto post = declared;
  post["egress"][0]["method"] = "POST";
  refused(post, "egress reads only with GET");
  auto many = declared;
  many["egress"] = json::array({weather, weather, weather, weather, weather});
  refused(many, "at most 4 egress templates");
  const auto web_version = service.CreateVersion(fixture.db_path, "csv-report", declared);
  Expect(web_version.at("egress") == json::array({weather}), "the version JSON has egress");
  {
    naim::ControllerStore web_store(fixture.db_path);
    web_store.Initialize();
    const auto stored = web_store.LoadSkillVersion("csv-report", web_version.at("version").get<int>());
    Expect(stored.has_value() && json::parse(stored->egress_json) == json::array({weather}),
           "the egress templates are stored");
    const auto web_chain = naim::controller::BuildSkillRunnerChain(web_store, *stored);
    Expect(web_chain.back().at("egress") == json::array({weather}),
           "the runner chain carries the egress templates");
  }

  const auto version = service.CreateVersion(fixture.db_path, "csv-report", payload);
  Expect(version.at("ctxGroups") == json::array({"files"}), "the version JSON has ctxGroups");
  Expect(version.at("egress") == json::array(), "a program without ctx.http has no egress");
  Expect(version.at("runtime").at("libraries") == "naim-skill-libs-2026.11" &&
             version.at("limits").at("ctx_calls") == 50 &&
             version.at("package").at("files").size() == 2 &&
             version.at("package").at("sha256").get<std::string>().size() == 64,
         "a program version gets the platform runtime, default limits and package hashes");
  const auto package = service.BuildPackagePayload(fixture.db_path, "csv-report",
                                                   version.at("version").get<int>());
  Expect(package.at("files")[0].at("path") == "skill.py" &&
             package.at("sha256") == version.at("package").at("sha256"),
         "the package payload has the files");

  service.CreateSkill(fixture.db_path, json{{"id", "parent"}, {"name", "Parent"}});
  service.CreateVersion(fixture.db_path, "parent", ProgramVersion("ParentSkill", {"read"}));
  refused(ProgramVersion("CsvReportSkill", {"read"}, std::make_pair("parent", 1)),
          "the parent version must be approved");
  service.ApproveVersion(fixture.db_path, "parent", 1);
  refused(ProgramVersion("CsvReportSkill", {"none"}, std::make_pair("parent", 1)),
          "a child declares the parent effects");
  refused(ProgramVersion("CsvReportSkill", {"read"}, std::make_pair("parent", 9)),
          "the parent version must exist");
  refused(ProgramVersion("CsvReportSkill", {"read"}, std::make_pair("parent", 1), {"knowledge"}),
          "a child declares the parent ctx groups");
  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  const auto chain =
      naim::controller::BuildSkillRunnerChain(store, *store.LoadSkillVersion("parent", 1));
  Expect(chain.at(0).at("ctxGroups") == json::array({"files"}),
         "the runner chain carries the ctx groups");
  std::cout << "ok: skills-factory-program-validation" << '\n';
}

void TestProgramReview() {
  Fixture fixture("skills-factory-review");
  auto runner = std::make_shared<FakeRunner>();
  const auto service = MakeService(runner);
  CreateSkill(service, fixture.db_path, "table-read");
  CreateSkill(service, fixture.db_path, "csv-report");
  service.CreateVersion(fixture.db_path, "table-read", ProgramVersion("TableSkill", {"read"}));

  runner->unavailable = true;
  ExpectThrows<naim::controller::SkillRunnerUnavailable>(
      [&] { service.ApproveVersion(fixture.db_path, "table-read", 1); },
      "approval needs the skill runner");
  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  Expect(store.LoadSkillVersion("table-read", 1)->review_status == "draft",
         "a runner fault keeps the draft");
  runner->unavailable = false;

  const auto approved = service.ApproveVersion(fixture.db_path, "table-read", 1);
  Expect(approved.at("review").at("status") == "approved" &&
             approved.at("review").at("checks").back() == "tests" &&
             approved.at("tests").contains("runAt"),
         "checks and tests approve a program version");
  Expect(runner->requests.size() == 2 && runner->requests[0].first == "check" &&
             runner->requests[0].second.at("chain").size() == 1 &&
             runner->requests[0].second.at("inputSchema") == json{{"type", "object"}} &&
             runner->requests[1].first == "test",
         "the runner gets the chain, the schemas and then the test request");

  service.CreateVersion(fixture.db_path, "csv-report",
                        ProgramVersion("CsvReportSkill", {"read"}, std::make_pair("table-read", 1)));
  runner->requests.clear();
  service.ApproveVersion(fixture.db_path, "csv-report", 1);
  const auto& chain = runner->requests[0].second.at("chain");
  Expect(chain.size() == 2 && chain[0].at("skillId") == "table-read" &&
             chain[1].at("skillId") == "csv-report" && chain[0].at("files").size() == 2,
         "the chain goes from the root skill with the package files");

  runner->check_passes = false;
  service.CreateVersion(fixture.db_path, "csv-report",
                        ProgramVersion("CsvReportSkill", {"read"}, std::make_pair("table-read", 1)));
  const auto rejected = service.ApproveVersion(fixture.db_path, "csv-report", 2);
  Expect(rejected.at("review").at("status") == "rejected" &&
             rejected.at("review").at("problems")[0].at("check") == "imports",
         "failed checks reject the version and keep the problems");
  runner->check_passes = true;
  runner->tests_pass = false;
  service.CreateVersion(fixture.db_path, "csv-report",
                        ProgramVersion("CsvReportSkill", {"read"}, std::make_pair("table-read", 1)));
  const auto failed = service.ApproveVersion(fixture.db_path, "csv-report", 3);
  Expect(failed.at("review").at("status") == "rejected" &&
             failed.at("review").at("reason") == "tests failed" &&
             failed.at("tests").at("failed") == 1,
         "failed tests reject the version");
  Expect(store.LoadSkillsFactorySkill("csv-report")->current_version == 1,
         "rejected versions do not become current");
  std::cout << "ok: skills-factory-program-review" << '\n';
}

// The version of `skill_id` that the child skill runs on now.
int ParentVersionOf(naim::ControllerStore& store, const std::string& child_id) {
  const auto child = store.LoadSkillsFactorySkill(child_id);
  return store.LoadSkillVersion(child_id, child->current_version)->extends->version;
}

void ApproveProgram(const SkillsFactoryService& service, const std::string& db_path,
                    const std::string& skill_id, const std::string& class_name,
                    const std::optional<std::pair<std::string, int>>& extends = std::nullopt) {
  const auto version = service.CreateVersion(db_path, skill_id,
                                             ProgramVersion(class_name, {"read"}, extends));
  service.ApproveVersion(db_path, skill_id, version.at("version").get<int>());
}

void TestCascadeAndRevocation() {
  Fixture fixture("skills-factory-cascade");
  auto runner = std::make_shared<FakeRunner>();
  const auto service = MakeService(runner);
  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  CreateSkill(service, fixture.db_path, "table-read");
  CreateSkill(service, fixture.db_path, "csv-report");
  ApproveProgram(service, fixture.db_path, "table-read", "TableSkill");
  ApproveProgram(service, fixture.db_path, "csv-report", "CsvReportSkill",
                 std::make_pair("table-read", 1));

  // A new parent version moves the child when its tests pass.
  ApproveProgram(service, fixture.db_path, "table-read", "TableSkill");
  auto child = store.LoadSkillsFactorySkill("csv-report");
  Expect(ParentVersionOf(store, "csv-report") == 2 &&
             json::parse(store.LoadSkillVersion("csv-report", child->current_version)->author_json)
                     .at("createdIn") == "cascade",
         "the child moves to the new parent version with a cascade version");

  // A failed move keeps the child on its current version, which still runs.
  runner->failing_skills = {"csv-report"};
  ApproveProgram(service, fixture.db_path, "table-read", "TableSkill");
  runner->failing_skills.clear();
  child = store.LoadSkillsFactorySkill("csv-report");
  Expect(ParentVersionOf(store, "csv-report") == 2 && child->blocked_reason.empty(),
         "a failed move keeps the child on its version");

  // Revoking the parent version that the child runs on moves the child to the
  // version that now runs (version 3), although version 2 was not current.
  service.RevokeVersion(fixture.db_path, "table-read", 2, json{{"reason", "wrong totals"}});
  Expect(store.LoadSkillsFactorySkill("table-read")->current_version == 3 &&
             ParentVersionOf(store, "csv-report") == 3,
         "the child of a revoked version moves to the current parent version");

  // Revoking the current version falls back to the newest valid version.
  service.RevokeVersion(fixture.db_path, "table-read", 3, json{{"reason", "bad parse"}});
  Expect(store.LoadSkillsFactorySkill("table-read")->current_version == 1 &&
             ParentVersionOf(store, "csv-report") == 1,
         "revocation falls back to the newest other approved version");

  // A failed move after a revocation blocks the child.
  runner->failing_skills = {"csv-report"};
  service.RevokeVersion(fixture.db_path, "table-read", 1, json{{"reason", "all wrong"}});
  runner->failing_skills.clear();
  child = store.LoadSkillsFactorySkill("csv-report");
  Expect(store.LoadSkillsFactorySkill("table-read")->current_version == 0 &&
             !child->blocked_reason.empty(),
         "a child without a valid parent version is blocked");

  // A blocked child is moved again when its parent gets a new version.
  ApproveProgram(service, fixture.db_path, "table-read", "TableSkill");
  child = store.LoadSkillsFactorySkill("csv-report");
  Expect(child->blocked_reason.empty() && ParentVersionOf(store, "csv-report") == 4,
         "a blocked child moves to the next approved parent version");

  ExpectThrows<SkillsFactoryService::Conflict>(
      [&] { service.RevokeVersion(fixture.db_path, "table-read", 1, json{{"reason", "x"}}); },
      "a revoked version cannot be revoked again");
  ExpectThrows<std::invalid_argument>(
      [&] { service.RevokeVersion(fixture.db_path, "csv-report", 1, json::object()); },
      "revocation needs a reason");
  ExpectThrows<SkillsFactoryService::Conflict>(
      [&] { service.DeleteSkill(fixture.db_path, "table-read", fixture.root.string()); },
      "a parent skill cannot be deleted while a child extends it");
  service.DeleteSkill(fixture.db_path, "csv-report", fixture.root.string());
  service.DeleteSkill(fixture.db_path, "table-read", fixture.root.string());
  Expect(!store.LoadSkillsFactorySkill("table-read") && store.LoadSkillVersions("table-read").empty() &&
             store.LoadSkillVersions("csv-report").empty(),
         "deletion removes the skills and their versions");
  std::cout << "ok: skills-factory-cascade-and-revocation" << '\n';
}

void TestGrandchildrenAndChainRules() {
  Fixture fixture("skills-factory-chain");
  auto runner = std::make_shared<FakeRunner>();
  const auto service = MakeService(runner);
  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  for (const char* id : {"root-skill", "middle-skill", "leaf-skill", "late-skill"}) {
    CreateSkill(service, fixture.db_path, id);
  }
  ApproveProgram(service, fixture.db_path, "root-skill", "RootSkill");
  ApproveProgram(service, fixture.db_path, "root-skill", "RootSkill");
  ApproveProgram(service, fixture.db_path, "middle-skill", "MiddleSkill",
                 std::make_pair("root-skill", 2));
  ApproveProgram(service, fixture.db_path, "leaf-skill", "LeafSkill",
                 std::make_pair("middle-skill", 1));

  // The middle skill moves, the leaf skill cannot: the leaf must not stay on
  // a middle version whose parent was revoked.
  runner->failing_skills = {"leaf-skill"};
  service.RevokeVersion(fixture.db_path, "root-skill", 2, json{{"reason", "leak"}});
  runner->failing_skills.clear();
  Expect(ParentVersionOf(store, "middle-skill") == 1 &&
             store.LoadSkillsFactorySkill("middle-skill")->blocked_reason.empty() &&
             !store.LoadSkillsFactorySkill("leaf-skill")->blocked_reason.empty(),
         "a revocation blocks the grandchild that cannot move");

  // No new child of a blocked skill, and no child of a chain with a revoked
  // version.
  ExpectThrows<std::invalid_argument>(
      [&] {
        const auto leaf = store.LoadSkillsFactorySkill("leaf-skill");
        service.CreateVersion(fixture.db_path, "late-skill",
                              ProgramVersion("LateSkill", {"read"},
                                             std::make_pair("leaf-skill", leaf->current_version)));
      },
      "a child of a blocked skill is refused");
  ExpectThrows<std::invalid_argument>(
      [&] {
        service.CreateVersion(fixture.db_path, "late-skill",
                              ProgramVersion("LateSkill", {"read"},
                                             std::make_pair("middle-skill", 1)));
      },
      "a child of a chain with a revoked version is refused");

  // A runner fault in a cascade rejects the cascade draft and blocks the
  // child after a revocation; the revocation itself succeeds.
  ApproveProgram(service, fixture.db_path, "root-skill", "RootSkill");
  Expect(ParentVersionOf(store, "middle-skill") == 3, "the middle skill follows root version 3");
  runner->unavailable = true;
  service.RevokeVersion(fixture.db_path, "root-skill", 3, json{{"reason", "all wrong"}});
  runner->unavailable = false;
  Expect(store.LoadSkillsFactorySkill("root-skill")->current_version == 1 &&
             !store.LoadSkillsFactorySkill("middle-skill")->blocked_reason.empty(),
         "a child is blocked when the runner cannot review its move");
  for (const auto& version : store.LoadAllSkillVersions()) {
    Expect(version.review_status != "draft", "no cascade draft waits for a review");
  }
  std::cout << "ok: skills-factory-grandchildren-and-chain-rules" << '\n';
}

void TestReviewOrderAndLimits() {
  Fixture fixture("skills-factory-limits");
  auto runner = std::make_shared<FakeRunner>();
  const auto service = MakeService(runner);
  CreateSkill(service, fixture.db_path, "notes");
  service.CreateVersion(fixture.db_path, "notes", Instructions("old draft"));
  service.CreateVersion(fixture.db_path, "notes", Instructions("new draft"));
  service.ApproveVersion(fixture.db_path, "notes", 2);
  ExpectThrows<SkillsFactoryService::Conflict>(
      [&] { service.ApproveVersion(fixture.db_path, "notes", 1); },
      "an older draft cannot replace a newer current version");
  for (int index = 0; index < 9; ++index) {
    service.CreateVersion(fixture.db_path, "notes", Instructions("draft"));
  }
  ExpectThrows<SkillsFactoryService::Conflict>(
      [&] { service.CreateVersion(fixture.db_path, "notes", Instructions("draft")); },
      "the number of drafts is limited");
  ExpectThrows<SkillsFactoryService::NotFound>(
      [&] { service.BuildVersionPayload(fixture.db_path, "notes", 99); },
      "a missing version is not found");
  std::cout << "ok: skills-factory-review-order-and-limits" << '\n';
}

void TestPlaneDetachAndGroups() {
  Fixture fixture("skills-factory-planes");
  auto runner = std::make_shared<FakeRunner>();
  const auto service = MakeService(runner);
  naim::ControllerStore store(fixture.db_path);
  store.Initialize();
  CreateSkill(service, fixture.db_path, "skill-alpha");
  store.ReplaceDesiredState(BuildDesiredState("factory-plane", {"skill-alpha"}), 3);
  auto payload = service.BuildSkillPayload(fixture.db_path, "skill-alpha");
  Expect(payload.at("plane_names") == json::array({"factory-plane"}),
         "the skill payload names the planes that use it");
  service.RenameGroup(fixture.db_path, json{{"from_path", "data"}, {"to_path", "tables"}});
  Expect(store.LoadSkillsFactorySkill("skill-alpha")->group_path == "tables",
         "group rename moves the skills");
  service.DeleteGroup(fixture.db_path, json{{"path", "tables"}});
  Expect(store.LoadSkillsFactorySkill("skill-alpha")->group_path.empty(),
         "group delete clears the skill group");
  service.DeleteSkill(fixture.db_path, "skill-alpha", fixture.root.string());
  Expect(!factory_was_locked, "the delete of a skill saves a plane with the factory locked");
  const auto state = store.LoadDesiredState("factory-plane");
  Expect(state && state->skills && state->skills->factory_skill_ids.empty(),
         "deletion detaches the skill from planes");
  std::cout << "ok: skills-factory-plane-detach-and-groups" << '\n';
}

}  // namespace

// A plane in the approve body: the skill runner of that plane reviews the
// version. Without it the runner of the controller process reviews.
void TestPlaneReviewRunner() {
  Fixture fixture("skills-factory-plane-review");
  auto runner = std::make_shared<FakeRunner>();
  std::vector<std::string> review_planes;
  const auto service = MakeService(runner, &review_planes);
  CreateSkill(service, fixture.db_path, "plane-made");
  service.CreateVersion(fixture.db_path, "plane-made", ProgramVersion("MadeSkill", {"read"}));
  ExpectThrows<std::invalid_argument>(
      [&] { service.ApproveVersion(fixture.db_path, "plane-made", 1, json{{"plane", 7}}); },
      "the plane must be a string");
  ExpectThrows<std::invalid_argument>(
      [&] { service.ApproveVersion(fixture.db_path, "plane-made", 1, json::array()); },
      "the approve body must be an object");
  const auto approved =
      service.ApproveVersion(fixture.db_path, "plane-made", 1, json{{"plane", "alpha"}});
  Expect(approved.at("review").at("status") == "approved" &&
             approved.at("tests").at("report") == "plane report",
         "the runner of the plane approves the version");
  Expect(review_planes == std::vector<std::string>{"alpha"} && runner->requests.size() == 2 &&
             runner->requests[0].first == "alpha:check" &&
             runner->requests[1].first == "alpha:test",
         "the plane runner gets the check and the test, the process runner nothing");
  runner->requests.clear();
  service.CreateVersion(fixture.db_path, "plane-made", ProgramVersion("MadeSkill", {"read"}));
  service.ApproveVersion(fixture.db_path, "plane-made", 2);
  Expect(review_planes.size() == 1 && runner->requests.size() == 2 &&
             runner->requests[0].first == "check",
         "an operator approval without a plane uses the runner of the process");
  std::cout << "ok: skills-factory-plane-review" << '\n';
}

int skills_factory_service_tests() {
  TestBuiltInSkills();
  TestInstructionsVersions();
  TestProgramValidation();
  TestProgramReview();
  TestCascadeAndRevocation();
  TestGrandchildrenAndChainRules();
  TestReviewOrderAndLimits();
  TestPlaneDetachAndGroups();
  TestPlaneReviewRunner();
  return 0;
}
