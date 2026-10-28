#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/state/desired_state_v2_renderer.h"
#include "naim/state/desired_state_v2_validator.h"
#include "naim/state/sqlite_store.h"
#include "plane/plane_mutation_service.h"
#include "skills/code_agent_common_skills.h"
#include "skills/knowledge_vault_common_skills.h"
#include "skills/mcp_common_skill.h"
#include "skills/plane_skill_catalog_service.h"
#include "skills/skills_factory_service.h"

namespace fs = std::filesystem;

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::DesiredState
BuildDesiredState(const std::string &plane_name,
                  const std::vector<std::string> &factory_skill_ids = {}) {
  json value{
      {"version", 2},
      {"plane_name", plane_name},
      {"plane_mode", "llm"},
      {"model",
       {
           {"source", {{"type", "local"}, {"path", "/models/qwen"}}},
           {"materialization",
            {{"mode", "reference"}, {"local_path", "/models/qwen"}}},
           {"served_model_name", plane_name + "-model"},
       }},
      {"runtime",
       {{"engine", "llama.cpp"},
        {"distributed_backend", "llama_rpc"},
        {"workers", 1}}},
      {"infer", {{"replicas", 1}}},
      {"skills",
       {
           {"enabled", true},
           {"factory_skill_ids", factory_skill_ids},
       }},
      {"app", {{"enabled", false}}},
  };
  naim::DesiredStateV2Validator::ValidateOrThrow(value);
  return naim::DesiredStateV2Renderer::Render(value);
}

naim::controller::PlaneMutationService MakeMutationService() {
  naim::controller::PlaneMutationService::Deps deps;
  deps.apply_desired_state = [](const std::string &db_path,
                                const naim::DesiredState &desired_state,
                                const std::string &, const std::string &) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    store.ReplaceDesiredState(desired_state);
    return 0;
  };
  deps.make_plane_service =
      [](const std::string &) -> naim::controller::PlaneService {
    throw std::runtime_error(
        "plane service should not be used in skills tests");
  };
  deps.enable_runtime_sync_after_apply = false;
  return naim::controller::PlaneMutationService(std::move(deps));
}

void SeedDesiredState(naim::ControllerStore &store,
                      const naim::DesiredState &desired_state,
                      int generation = 1) {
  store.ReplaceDesiredState(desired_state, generation);
  const auto plane = store.LoadPlane(desired_state.plane_name);
  Expect(plane.has_value(), "plane should exist after replacing desired state");
}

json FindSkillById(const json &skills, const std::string &skill_id) {
  for (const auto &skill : skills) {
    if (skill.value("id", std::string{}) == skill_id) {
      return skill;
    }
  }
  throw std::runtime_error("skill '" + skill_id + "' not found in payload");
}

} // namespace

int skills_factory_service_tests() {

  const auto suffix =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const fs::path temp_root =
      fs::temp_directory_path() /
      ("naim-skills-factory-service-tests-" + std::to_string(suffix));
  std::error_code error;
  fs::remove_all(temp_root, error);
  fs::create_directories(temp_root);
  const fs::path db_path = temp_root / "controller.sqlite";

  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    SeedDesiredState(store, BuildDesiredState("factory-plane", {"skill-alpha"}),
                     3);
    store.UpsertSkillsFactorySkill(naim::SkillsFactorySkillRecord{
        "skill-alpha",
        "Alpha skill",
        "alpha/core",
        "Canonical alpha description",
        "canonical alpha content",
        {"alpha", "core"},
        true,
        "",
        "",
    });
    store.UpsertPlaneSkillBinding(naim::PlaneSkillBindingRecord{
        "factory-plane",
        "skill-alpha",
        false,
        {"session-a"},
        {"naim://alpha"},
        "",
        "",
    });

    naim::controller::SkillsFactoryService factory_service(
        MakeMutationService(),
        [](const std::string &, const std::string &,
           const std::string &fallback) { return fallback; });
    const auto first =
        factory_service.BuildSkillPayload(db_path.string(), "naim-mcp");
    Expect(first.at("id") == "naim-mcp" && !first.at("internal").get<bool>(),
           "direct lookup must seed the public MCP skill before list access");
    const auto content = first.at("content").get<std::string>();
    Expect(content == naim::controller::McpCommonSkillRecord().content &&
               content.find("# Training graphs") != std::string::npos &&
               content.find("references/training.md") == std::string::npos,
           "catalog content must contain the complete resolved archive text");
    naim::ControllerStore reopened(db_path.string());
    reopened.Initialize();
    Expect(reopened.LoadSkillsFactorySkill("naim-mcp")->content == content,
           "MCP skill must survive reopening canonical storage");
    const auto attached = BuildDesiredState("mcp-plane", {"naim-mcp"});
    SeedDesiredState(store, attached);
    naim::controller::PlaneSkillCatalogService plane_catalog(
        MakeMutationService(),
        [](const std::string &, const std::string &,
           const std::string &fallback) { return fallback; });
    const auto plane_skill = plane_catalog.BuildSkillPayload(
        db_path.string(), "mcp-plane", "naim-mcp");
    Expect(
        plane_skill.at("content") == content &&
            plane_skill.at("allowed_tools").empty(),
        "attachment must expose the skill without granting tool permissions");
    const auto payload = factory_service.BuildListPayload(db_path.string());
    Expect(payload.at("storage_backend") == "rocksdb",
           "factory catalog should identify canonical RocksDB storage");
    const auto expected_seeded_skill_count =
        2 + naim::controller::CodeAgentCommonSkillIds().size() +
        naim::controller::KnowledgeVaultCommonSkillIds().size();
    Expect(payload.at("skills").size() == expected_seeded_skill_count,
           "factory list should contain seeded built-in skills");
    Expect(payload.at("groups").size() == 0,
           "factory list should start without explicit groups");
    const auto &item = FindSkillById(payload.at("skills"), "skill-alpha");
    Expect(item.at("id").get<std::string>() == "skill-alpha",
           "factory skill id mismatch");
    Expect(item.at("plane_count").get<int>() == 1,
           "factory skill plane_count mismatch");
    Expect(item.at("plane_names").get<std::vector<std::string>>() ==
               std::vector<std::string>({"factory-plane"}),
           "factory skill plane_names mismatch");
    Expect(item.at("group_path").get<std::string>() == "alpha/core",
           "factory skill group_path mismatch");
    Expect(item.at("match_terms").get<std::vector<std::string>>() ==
               std::vector<std::string>({"alpha", "core"}),
           "factory skill match_terms mismatch");
    Expect(item.at("internal").get<bool>(),
           "factory skill internal flag mismatch");

    const auto &common_item =
        FindSkillById(payload.at("skills"), "knowledge-vault-replica-search");
    Expect(common_item.at("group_path").get<std::string>().empty(),
           "common Knowledge Vault skill should not belong to a group");
    Expect(!common_item.at("internal").get<bool>(),
           "common Knowledge Vault skill should be user-visible");
    for (const auto &definition :
         naim::controller::CodeAgentCommonSkillDefinitions()) {
      const std::string content = definition.content;
      Expect(content.find("buildhost") == std::string::npos &&
                 content.find("gpu01") == std::string::npos,
             "common code-agent skill content must not bind deployment to a "
             "device name");
      for (const auto &term : definition.match_terms) {
        Expect(term != "buildhost" && term != "gpu01",
               "common code-agent skill matching must not bind deployment to "
               "a device name");
      }
    }
    const auto &remote_ops_item =
        FindSkillById(payload.at("skills"), "code-agent-remote-ops");
    Expect(remote_ops_item.at("group_path").get<std::string>() ==
               "code-agent/operations",
           "stable remote ops skill should be grouped under code-agent "
           "operations");
    Expect(
        store.LoadSkillsFactorySkill("code-agent-build-and-test").has_value(),
        "stable build-and-test skill record should be seeded");
    for (const auto &skill_id : naim::controller::CodeAgentCommonSkillIds()) {
      Expect(!skill_id.starts_with("skill-"),
             "seeded code-agent skills should use stable semantic ids");
    }

    const auto deleted = factory_service.DeleteSkill(
        db_path.string(), "skill-alpha", temp_root.string());
    Expect(deleted.at("status").get<std::string>() == "deleted",
           "factory delete should return deleted status");
    Expect(!store.LoadSkillsFactorySkill("skill-alpha").has_value(),
           "factory delete should remove canonical record");
    Expect(!store.LoadPlaneSkillBinding("factory-plane", "skill-alpha")
                .has_value(),
           "factory delete should remove plane binding");
    const auto next_state = store.LoadDesiredState("factory-plane");
    Expect(next_state.has_value(),
           "factory delete should keep plane desired state");
    Expect(next_state->skills.has_value() &&
               next_state->skills->factory_skill_ids.empty(),
           "factory delete should detach skill id from plane desired state");
    std::cout << "ok: factory-delete-detaches-all-planes" << '\n';
  }

  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    auto desired_state =
        BuildDesiredState("knowledge-plane", {"existing-skill"});
    naim::KnowledgeSettings knowledge;
    knowledge.enabled = true;
    desired_state.knowledge = knowledge;

    const bool changed = naim::controller::EnsureKnowledgeVaultCommonSkills(
        store, &desired_state);
    Expect(
        changed,
        "Knowledge Vault common skills should be attached to eligible planes");
    Expect(desired_state.skills->factory_skill_ids ==
               std::vector<std::string>({
                   "existing-skill",
                   "knowledge-vault-replica-search",
                   "knowledge-vault-replica-answer-with-citations",
                   "knowledge-vault-replica-gap-check",
               }),
           "Knowledge Vault common skills should append after existing ids");
    Expect(store.LoadSkillsFactorySkill("knowledge-vault-replica-search")
               .has_value(),
           "Knowledge Vault common skill records should be seeded");

    auto non_knowledge_state =
        BuildDesiredState("no-knowledge-plane", {"existing-skill"});
    const bool non_knowledge_changed =
        naim::controller::AttachKnowledgeVaultCommonSkills(
            &non_knowledge_state);
    Expect(!non_knowledge_changed &&
               non_knowledge_state.skills->factory_skill_ids ==
                   std::vector<std::string>({"existing-skill"}),
           "Knowledge Vault common skills should not attach without enabled "
           "knowledge");
    std::cout << "ok: knowledge-vault-common-skills-auto-attach" << '\n';
  }

  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    store.UpsertSkillsFactorySkill(naim::SkillsFactorySkillRecord{
        "skill-mirror-a",
        "Mirror A",
        "test/mirror",
        "Mirror A description",
        "Mirror A content",
        {"mirror-a"},
        false,
        "",
        "",
    });
    store.UpsertSkillsFactorySkill(naim::SkillsFactorySkillRecord{
        "skill-mirror-b",
        "Mirror B",
        "test/mirror",
        "Mirror B description",
        "Mirror B content",
        {"mirror-b"},
        false,
        "",
        "",
    });

    SeedDesiredState(store,
                     BuildDesiredState("binding-mirror-plane",
                                       {"skill-mirror-a", "skill-mirror-b"}),
                     7);
    const auto first_binding =
        store.LoadPlaneSkillBinding("binding-mirror-plane", "skill-mirror-a");
    Expect(first_binding.has_value(),
           "desired-state save should create missing skill binding");
    Expect(first_binding->enabled,
           "auto-created skill binding should default to enabled");

    store.UpsertPlaneSkillBinding(naim::PlaneSkillBindingRecord{
        "binding-mirror-plane",
        "skill-mirror-a",
        false,
        {"session-preserved"},
        {"naim://preserved"},
        "",
        "",
    });
    SeedDesiredState(
        store, BuildDesiredState("binding-mirror-plane", {"skill-mirror-a"}),
        8);
    const auto preserved =
        store.LoadPlaneSkillBinding("binding-mirror-plane", "skill-mirror-a");
    Expect(preserved.has_value(),
           "desired-state save should preserve kept skill binding");
    Expect(!preserved->enabled,
           "desired-state save should not overwrite binding enabled flag");
    Expect(preserved->session_ids ==
               std::vector<std::string>({"session-preserved"}),
           "desired-state save should preserve binding session ids");
    Expect(
        !store.LoadPlaneSkillBinding("binding-mirror-plane", "skill-mirror-b")
             .has_value(),
        "desired-state save should remove detached skill binding");
    std::cout << "ok: desired-state-mirrors-plane-skill-bindings" << '\n';
  }

  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    store.UpsertSkillsFactorySkill(naim::SkillsFactorySkillRecord{
        "skill-grouped",
        "Grouped skill",
        "lt-cypher/market/forecast",
        "Grouped skill description",
        "Grouped skill content",
        {"grouped"},
        false,
        "",
        "",
    });
    naim::controller::SkillsFactoryService factory_service(
        MakeMutationService(),
        [](const std::string &, const std::string &,
           const std::string &fallback) { return fallback; });

    const auto created_group = factory_service.CreateGroup(
        db_path.string(), json{{"path", "lt-cypher/demoexchange/auth"}});
    Expect(created_group.at("path").get<std::string>() ==
               "lt-cypher/demoexchange/auth",
           "factory group create should normalize and return path");

    const auto renamed_group = factory_service.RenameGroup(
        db_path.string(),
        json{{"from_path", "lt-cypher"}, {"to_path", "lt-demoapp"}});
    Expect(renamed_group.at("to_path").get<std::string>() == "lt-demoapp",
           "factory group rename should return new path");

    const auto grouped_skill = store.LoadSkillsFactorySkill("skill-grouped");
    Expect(grouped_skill.has_value(),
           "renamed grouped skill should still exist");
    Expect(grouped_skill->group_path == "lt-demoapp/market/forecast",
           "group rename should rewrite skill group path");

    const auto list_after_rename =
        factory_service.BuildListPayload(db_path.string());
    Expect(!list_after_rename.at("groups").empty(),
           "group list should include explicit groups after rename");

    const auto deleted_group = factory_service.DeleteGroup(
        db_path.string(), json{{"path", "lt-demoapp/demoexchange"}});
    Expect(deleted_group.at("status").get<std::string>() == "deleted",
           "factory group delete should return deleted status");

    const auto list_after_delete =
        factory_service.BuildListPayload(db_path.string());
    bool found_demoexchange_group = false;
    for (const auto &entry : list_after_delete.at("groups")) {
      if (entry.at("path").get<std::string>() == "lt-demoapp/demoexchange/auth") {
        found_demoexchange_group = true;
      }
    }
    Expect(!found_demoexchange_group,
           "deleted subtree group should be removed from explicit groups");
    std::cout << "ok: factory-group-create-rename-delete" << '\n';
  }

  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
    SeedDesiredState(store, BuildDesiredState("catalog-plane"), 5);

    naim::controller::PlaneSkillCatalogService catalog_service(
        MakeMutationService(),
        [](const std::string &, const std::string &,
           const std::string &fallback) { return fallback; });

    const auto nullable_catalog_skill = catalog_service.CreateSkill(
        db_path.string(), "catalog-plane",
        json{{"name", "Nullable catalog skill"},
             {"description", "Current client optional fields"},
             {"content", "Use the supplied source."},
             {"output_contract", nullptr}, {"execution_mode", nullptr}},
        temp_root.string());
    Expect(nullable_catalog_skill.at("output_contract") == "" &&
               nullable_catalog_skill.at("execution_mode") == "",
           "catalog create should accept absent optional client contracts as null");
    (void)catalog_service.DeleteSkill(
        db_path.string(), "catalog-plane",
        nullable_catalog_skill.at("id").get<std::string>(), temp_root.string());

    json catalog_match_terms = json::array();
    for (std::size_t index = 0; index < 128; ++index) {
      catalog_match_terms.push_back("catalog-term-" + std::to_string(index));
    }
    const auto bounded_catalog_skill = catalog_service.CreateSkill(
        db_path.string(), "catalog-plane",
        json{{"name", "Bounded catalog skill"},
             {"description", "Uses the supported match term limit"},
             {"content", "Use the declared catalog contract."},
             {"match_terms", catalog_match_terms}},
        temp_root.string());
    Expect(bounded_catalog_skill.at("match_terms").size() == 128,
           "catalog create should accept 128 match terms");
    (void)catalog_service.DeleteSkill(
        db_path.string(), "catalog-plane",
        bounded_catalog_skill.at("id").get<std::string>(), temp_root.string());

    catalog_match_terms.push_back("catalog-term-128");
    bool rejected_catalog_match_terms = false;
    try {
      (void)catalog_service.CreateSkill(
          db_path.string(), "catalog-plane",
          json{{"name", "Oversized catalog skill"},
               {"description", "Exceeds the supported match term limit"},
               {"content", "Use the declared catalog contract."},
               {"match_terms", catalog_match_terms}},
          temp_root.string());
    } catch (const std::invalid_argument &) {
      rejected_catalog_match_terms = true;
    }
    Expect(rejected_catalog_match_terms,
           "catalog create should reject 129 match terms");

    const auto created = catalog_service.CreateSkill(
        db_path.string(), "catalog-plane",
        json{
            {"name", "Catalog skill"},
            {"description", "Plane-owned binding using canonical content"},
            {"content", "always answer CATALOG-SKILL"},
            {"match_terms", json::array({"catalog", "canonical"})},
            {"internal", true},
            {"enabled", false},
            {"session_ids", json::array({"session-1", "session-2"})},
            {"naim_links", json::array({"naim://one"})},
        },
        temp_root.string());
    const auto skill_id = created.at("id").get<std::string>();
    Expect(!skill_id.empty(), "catalog create should return a skill id");
    Expect(created.at("enabled").get<bool>() == false,
           "catalog create should preserve enabled flag");
    Expect(created.at("session_ids").get<std::vector<std::string>>() ==
               std::vector<std::string>({"session-1", "session-2"}),
           "catalog create should persist session_ids");

    const auto canonical = store.LoadSkillsFactorySkill(skill_id);
    Expect(canonical.has_value(),
           "catalog create should upsert canonical record");
    Expect(canonical->content == "always answer CATALOG-SKILL",
           "catalog create should persist canonical content");
    Expect(canonical->match_terms ==
               std::vector<std::string>({"catalog", "canonical"}),
           "catalog create should persist canonical match_terms");
    Expect(canonical->internal,
           "catalog create should persist canonical internal flag");
    const auto binding = store.LoadPlaneSkillBinding("catalog-plane", skill_id);
    Expect(binding.has_value(), "catalog create should persist plane binding");
    Expect(!binding->enabled,
           "catalog create should persist plane-local enabled=false");
    const auto state_after_create = store.LoadDesiredState("catalog-plane");
    Expect(state_after_create.has_value(),
           "catalog create should keep plane desired state");
    Expect(state_after_create->skills.has_value() &&
               state_after_create->skills->factory_skill_ids ==
                   std::vector<std::string>({skill_id}),
           "catalog create should attach skill id to plane desired state");

    const auto listed =
        catalog_service.BuildListPayload(db_path.string(), "catalog-plane");
    Expect(listed.at("skills").size() == 1,
           "catalog list should contain one attached skill");
    Expect(listed.at("skills").front().at("content").get<std::string>() ==
               "always answer CATALOG-SKILL",
           "catalog list should merge canonical content");

    const auto deleted = catalog_service.DeleteSkill(
        db_path.string(), "catalog-plane", skill_id, temp_root.string());
    Expect(deleted.at("status").get<std::string>() == "deleted",
           "catalog delete should return deleted status");
    Expect(store.LoadSkillsFactorySkill(skill_id).has_value(),
           "catalog delete should keep canonical record");
    Expect(!store.LoadPlaneSkillBinding("catalog-plane", skill_id).has_value(),
           "catalog delete should remove plane binding");
    const auto state_after_delete = store.LoadDesiredState("catalog-plane");
    Expect(state_after_delete.has_value(),
           "catalog delete should keep plane desired state");
    Expect(state_after_delete->skills.has_value() &&
               state_after_delete->skills->factory_skill_ids.empty(),
           "catalog delete should detach skill id from plane desired state");

    naim::SkillsFactorySkillRecord reusable;
    reusable.id = "canonical-reusable";
    reusable.name = "Reusable canonical skill";
    reusable.description = "Attached without copying its content";
    reusable.content = "canonical content";
    reusable.match_terms = {"reusable"};
    store.UpsertSkillsFactorySkill(reusable);
    const auto attached = catalog_service.AttachCanonicalSkill(
        db_path.string(), "catalog-plane", reusable.id, temp_root.string());
    Expect(attached.at("id").get<std::string>() == reusable.id &&
               attached.at("enabled").get<bool>(),
           "catalog attach should enable an existing canonical skill");
    const auto state_after_attach = store.LoadDesiredState("catalog-plane");
    Expect(state_after_attach.has_value() &&
               state_after_attach->skills.has_value() &&
               state_after_attach->skills->enabled &&
               state_after_attach->skills->factory_skill_ids ==
                   std::vector<std::string>({reusable.id}),
           "catalog attach should add the canonical id to plane desired state");
    catalog_service.AttachCanonicalSkill(db_path.string(), "catalog-plane",
                                         reusable.id, temp_root.string());
    const auto state_after_idempotent_attach =
        store.LoadDesiredState("catalog-plane");
    Expect(state_after_idempotent_attach->skills->factory_skill_ids ==
               std::vector<std::string>({reusable.id}),
           "catalog attach should be idempotent");
    std::cout << "ok: plane-catalog-create-and-detach" << '\n';
  }

  {
    naim::controller::SkillsFactoryService factory_service(
        MakeMutationService(),
        [](const std::string &, const std::string &,
           const std::string &fallback) { return fallback; });

    bool rejected_oversized_name = false;
    try {
      (void)factory_service.CreateSkill(
          db_path.string(),
          json{{"name", std::string(161, 'n')},
               {"description", "Bounded canonical skill"},
               {"content", "Use the declared contract."},
               {"match_terms", json::array({"bounded"})}});
    } catch (const std::invalid_argument &) {
      rejected_oversized_name = true;
    }
    Expect(rejected_oversized_name,
           "factory create should reject an oversized skill name");

    json factory_match_terms = json::array();
    for (std::size_t index = 0; index < 128; ++index) {
      factory_match_terms.push_back("factory-term-" + std::to_string(index));
    }
    const auto bounded_factory_skill = factory_service.CreateSkill(
        db_path.string(),
        json{{"name", "Bounded canonical skill"},
             {"description", "Uses the supported match term limit"},
             {"content", "Use the declared factory contract."},
             {"match_terms", factory_match_terms}});
    Expect(bounded_factory_skill.at("match_terms").size() == 128,
           "factory create should accept 128 match terms");

    factory_match_terms.push_back("factory-term-128");
    bool rejected_factory_match_terms = false;
    try {
      (void)factory_service.CreateSkill(
          db_path.string(),
          json{{"name", "Oversized canonical skill"},
               {"description", "Exceeds the supported match term limit"},
               {"content", "Use the declared factory contract."},
               {"match_terms", factory_match_terms}});
    } catch (const std::invalid_argument &) {
      rejected_factory_match_terms = true;
    }
    Expect(rejected_factory_match_terms,
           "factory create should reject 129 match terms");

    naim::ControllerStore store(db_path.string());
    store.Initialize();
    naim::SkillsFactorySkillRecord malformed;
    malformed.id = "malformed-routing-contract";
    malformed.name = "Malformed routing contract";
    malformed.description = "Fixture with invalid persisted JSON";
    malformed.content = "Remain listable even when one stored extension is corrupt.";
    malformed.match_terms = {"malformed routing"};
    malformed.routing_contract_json = "{invalid";
    store.UpsertSkillsFactorySkill(malformed);
    const auto payload =
        factory_service.BuildSkillPayload(db_path.string(), malformed.id);
    Expect(payload.at("routing_contract").is_object() &&
               payload.at("routing_contract").empty(),
           "invalid stored routing JSON should degrade to an empty object");
    std::cout << "ok: skill-contract-validation-and-defensive-read" << '\n';
  }

  return 0;
}
