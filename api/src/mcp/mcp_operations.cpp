#include "naim/api/mcp/mcp_operations.h"
#include "naim/control/auth/mcp_keys.h"
#include <algorithm>
#include <cctype>
#include <nlohmann/json-schema.hpp>
#include <stdexcept>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
Json Schema(const std::string &path, bool body, bool revision) {
  Json properties = Json::object(), required = Json::array();
  for (const auto *field : {"id", "action_id", "type", "version"}) {
    if (path.find("{" + std::string(field) + "}") == std::string::npos)
      continue;
    properties[field] = {{"type", "string"},
                         {"minLength", 1},
                         {"maxLength", 200},
                         {"pattern", "^[A-Za-z0-9_.:-]+$"}};
    required.push_back(field);
  }
  if (body) {
    properties["body"] = {{"type", "object"}};
    required.push_back("body");
  }
  properties["query"] = {
      {"type", "object"},
      {"maxProperties", 20},
      {"additionalProperties", {{"type", "string"}, {"maxLength", 500}}}};
  if (revision) {
    properties["body"]["properties"] = {
        {"revision",
         {{"type", "integer"},
          {"minimum",
           path.find("model-library") != std::string::npos ? 0 : 1}}}};
    properties["body"]["required"] = Json::array({"revision"});
  }
  return {{"type", "object"},
          {"properties", properties},
          {"required", required},
          {"additionalProperties", false}};
}
Json Op(const char *id, const char *module, const char *method,
        const char *path, const char *description, bool manage = false,
        bool body = false, bool revision = false) {
  auto schema = Schema(path, body, revision);
  if (body) {
    auto &fields = schema["properties"]["body"]["properties"];
    if (!fields.is_object())
      fields = Json::object();
    const std::string name(id);
    const auto field = [&](const char *key, const char *type, const char *help,
                           bool required = true) {
      fields[key] = {{"type", type}, {"description", help}};
      if (required) {
        auto &list = schema["properties"]["body"]["required"];
        if (!list.is_array())
          list = Json::array();
        list.push_back(key);
      }
    };
    if (name == "knowledge.graph.overview" ||
        name == "knowledge.graph.neighborhood" || name == "knowledge.route") {
      field("plane_id", "string",
            "Plane whose owned and selected records can be read.", false);
      field("scope_ids", "array", "Authorized knowledge scopes.", false);
      field("selected_knowledge_ids", "array",
            "Existing authorized selections. Links do not grant access.",
            false);
      for (const auto *key : {"scope_ids", "selected_knowledge_ids"})
        fields[key]["items"] = {{"type", "string"}};
      if (name == "knowledge.route") {
        field("query", "string", "Search terms for explicit index navigation.");
        field("limit", "integer", "Maximum routing candidates, up to 200.",
              false);
      } else {
        field("max_nodes", "integer", "Maximum visible nodes, up to 10000.",
              false);
        field("max_edges", "integer", "Maximum visible relations, up to 40000.",
              false);
        field("snapshot_id", "string",
              "Graph snapshot from the preceding read.", false);
        field("relation_types", "array",
              "Optional relation types, including index_entry.", false);
        fields["relation_types"]["items"] = {{"type", "string"}};
        field("direction", "string", "both, incoming, or outgoing.", false);
        if (name == "knowledge.graph.overview")
          field("cursor", "string",
                "Opaque next_cursor from the preceding overview.", false);
        else {
          field("center_id", "string",
                "Block id or logical knowledge id to expand.", false);
          field("center_ids", "array",
                "Block or logical ids to expand together.", false);
          fields["center_ids"]["items"] = {{"type", "string"}};
          field("depth", "integer", "Traversal depth, zero to four.", false);
        }
      }
    }
    if (name == "models.download") {
      field("source_type", "string",
            "huggingface_repo imports a repository as one model directory. "
            "Omit it for direct file URLs in source_urls.",
            false);
      field("source_repo", "string",
            "Hugging Face repository, owner/name. A gated repository needs "
            "the token saved in NAIM Settings and accepted terms.",
            false);
      field("source_revision", "string", "Branch, tag or commit. Default: main.",
            false);
      field("source_urls", "array", "Direct file URLs to import.", false);
      fields["source_urls"]["items"] = {{"type", "string"}};
      field("format", "string",
            "Output format: gguf, or model-directory to keep a vLLM model "
            "directory unchanged.",
            false);
      field("target_node_name", "string",
            "Registered node for the files; omit to use the storage node.",
            false);
      field("target_subdir", "string",
            "Folder under the model directory; default is the repository name.",
            false);
      field("model_id", "string", "Optional catalog id for the new model.",
            false);
    }
    if (name == "models.quantize") {
      field("source_path", "string", "Model path from models.list.");
      field("quantization", "string",
            "GGUF type such as Q8_0 or Q4_K_M, or vllm_fp8_scales.");
      field("target_node_name", "string", "Worker node for the job.", false);
    }
    if (name == "models.jobs.stop" || name == "models.jobs.resume" ||
        name == "models.jobs.hide")
      field("job_id", "string", "Job id from models.jobs.");
    if (name == "planes.update")
      field("patch", "object",
            "JSON merge patch for desired_state_v2 from planes.get. Send only "
            "changed fields; null removes a field. Example: "
            "{\"runtime\":{\"engine\":\"vllm\"}}.");
    if (name == "models.update" || name == "models.delete")
      field("model_id", "string", "Stable id from models.list.");
    if (name == "models.update") {
      field("metadata", "object",
            "Editable name, description and tags. Weights are immutable.");
      fields["metadata"]["properties"] = {
          {"name", {{"type", "string"}}},
          {"description", {{"type", "string"}}},
          {"tags", {{"type", "array"}, {"items", {{"type", "string"}}}}}};
      fields["metadata"]["additionalProperties"] = false;
    }
    if (name == "storage.policy.update") {
      field("automatic_cleanup", "boolean",
            "Release unused verified local copies automatically.", false);
      field("reserve_gib", "number", "Minimum free space in GiB.", false);
      field("reserve_percent", "number",
            "Minimum free space as a percentage; the larger reserve applies.",
            false);
    }
    if (name == "training.cleanup.plan")
      field("keep_artifact_id", "string", "Checked winning model artifact id.");
    if (name == "training.storage.execute" ||
        name == "training.storage.status" ||
        name == "training.storage.cancel" ||
        name == "training.cleanup.execute" ||
        name == "training.cleanup.status" || name == "models.deletion.status")
      field("plan_id", "string",
            "Cleanup plan id returned by preview or deletion.");
    if (name == "models.deletion.status")
      field("run_id", "string", "Source run id returned by deletion.");
    if (name == "training.draft.create" || name == "training.draft.update" ||
        name == "training.plan.create") {
      field("output_name", "string",
            "Name shown in History and the saved model.", false);
      field("graph", "object",
            "Nodes and typed edges. Read training.blocks with detail=true for "
            "required block fields.",
            false);
      field("storage_node", "string",
            "Registered storage node from training.resources.", false);
      field("gpu_budget_hours", "number",
            "Total GPU hours for the graph, including retries and checks.",
            false);
      field("experiment_budget_id", "string",
            "Optional owned shared experiment budget. All connected runs "
            "consume its existing total limit.",
            false);
    }
    if (name == "training.recover") {
      field("action", "string",
            "Reconcile the previous execution before a new attempt. "
            "retry_transfer publishes retained output without training again. "
            "finalize_result verifies a timed-out export on CPU with "
            "executor_update.");
      fields["action"]["enum"] = Json::array(
          {"reconcile", "new_attempt", "retry_transfer", "finalize_result"});
      field("settings", "object",
            "Changed fields from the affected block schema for new_attempt.",
            false);
      field("gpu_budget_hours", "number",
            "Run limit for new_attempt. This does not raise the shared "
            "experiment limit or the key allowance. Use "
            "training.budget.increase for an authorized experiment increase.",
            false);
      field(
          "executor_update", "string",
          "Checked executor version SHA from this action's executor_versions. "
          "Use with new_attempt or finalize_result.",
          false);
      field(
          "update_pending_executor", "boolean",
          "Apply this compatible executor update to pending dependent actions. "
          "Requires executor_update.",
          false);
      field("recovery_input", "object",
            "Optional checked recovery source: mode and version from the "
            "action's recovery options.",
            false);
    }
    if (name == "training.budget.increase")
      field("limit_hours", "number",
            "New total experiment limit in GPU-hours. Increase only with "
            "explicit user approval. The key allowance remains unchanged.");
    if (name == "storage.browse") {
      field("node_name", "string",
            "Registered storage node from storage.resources.");
      field("relative_path", "string",
            "Directory relative to the managed storage root.", false);
    }
    if (name == "skills.create" || name == "skills.update") {
      field("name", "string", "Skill name.", name == "skills.create");
      field("group_path", "string", "Group path, for example tables/reports.",
            false);
      field("internal", "boolean", "Hide the skill from users.", false);
      if (name == "skills.create")
        field("id", "string",
              "Optional skill id: lowercase letters, digits and '-'. A "
              "program skill needs this form.",
              false);
    }
    if (name == "skills.version.create") {
      field("kind", "string",
            "instructions: prompt text. program: Python package that the "
            "skill runner checks and tests.");
      fields["kind"]["enum"] = Json::array({"instructions", "program"});
      field("usage", "string",
            "Markdown. Program usage has the sections When to use, Arguments, "
            "Result and Limits.");
      field("extends", "object",
            "Program only: approved parent {skillId, version}.", false);
      field("entrypoint", "string", "Program only: module:Class.", false);
      field("inputSchema", "object", "Program only: JSON Schema.", false);
      field("outputSchema", "object", "Program only: JSON Schema.", false);
      field("effects", "array",
            "Program only: none, read, write, network, device.", false);
      fields["effects"]["items"] = {{"type", "string"}};
      field("ctxGroups", "array",
            "Program only: the ctx groups that the code uses: files, devices, "
            "ui, knowledge, http. A child declares the groups of its parent.",
            false);
      fields["ctxGroups"]["items"] = {{"type", "string"}};
      field("egress", "array",
            "Program with ctx.http only: the public GET templates "
            "[{method: GET, url: https://host/path/{arg}?q={arg}, args: "
            "{arg: {maxChars}}}] that the code reads.",
            false);
      fields["egress"]["items"] = {{"type", "object"}};
      field("limits", "object",
            "Program only: timeout_ms, memory_mb, output_kb, ctx_calls.",
            false);
      field("package", "object",
            "Program only: {files:[{path, contentBase64}]}.", false);
      field("author", "object", "{model, session, createdIn}.", false);
    }
    if (name == "skills.version.revoke")
      field("reason", "string", "Why the version may not run.");
    if (name == "training.plan.create") {
      field("parameters", "object",
            "Values from the selected plan's parameters declaration. Read "
            "training.plans "
            "with options.type=plan id and detail=true.");
      schema["properties"]["body"]["required"] =
          Json::array({"output_name", "gpu_budget_hours", "parameters"});
    }
  }
  if (std::string(id) == "training.metrics" ||
      std::string(id) == "training.logs" ||
      std::string(id) == "training.events")
    schema["properties"]["id"]["description"] =
        "Worker job id from run.stages[].job_ids, not the run id.";
  return {{"id", id},
          {"module", module},
          {"manage", manage},
          {"method", method},
          {"path", path},
          {"description", description},
          {"input_schema", schema}};
}
bool Sensitive(std::string name) {
  std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  const bool public_token_field =
      name == "tokenizer" || name == "tokenizer_path" || name == "max_tokens" ||
      name == "max_new_tokens" || name == "input_tokens" ||
      name == "output_tokens" || name == "total_tokens" ||
      name == "tokens_per_second" || name == "token_count" ||
      name == "num_tokens" || name == "ctc_beam_tokens" ||
      // Plane desired state limits, not credentials.
      name == "max_prompt_tokens" || name == "token_budget" ||
      name == "max_num_batched_tokens" ||
      name == "max_total_completion_tokens" ||
      name == "num_speculative_tokens" ||
      name == "knowledge_context_token_budget" ||
      name == "thinking_token_budget";
  return (!public_token_field && name.find("token") != std::string::npos) ||
         name.find("secret") != std::string::npos ||
         name.find("password") != std::string::npos ||
         name.find("private_key") != std::string::npos ||
         name.find("credential") != std::string::npos ||
         name == "environment" || name == "env" || name == "env_file" ||
         name == "headers" || name == "authorization";
}
Json Redact(const Json &value, int depth = 0) {
  if (depth > 32)
    return {{"omitted", "Depth limit. Read a specific object."}};
  if (value.is_object()) {
    Json result = Json::object();
    for (const auto &[name, item] : value.items()) {
      if (Sensitive(name))
        continue;
      if (name.ends_with("_json") && item.is_string()) {
        const auto parsed =
            Json::parse(item.get<std::string>(), nullptr, false);
        if (!parsed.is_discarded())
          result[name] = Redact(parsed, depth + 1);
        continue;
      }
      result[name] = Redact(item, depth + 1);
    }
    return result;
  }
  if (value.is_array()) {
    Json result = Json::array();
    for (const auto &item : value)
      result.push_back(Redact(item, depth + 1));
    return result;
  }
  return value;
}
} // namespace
Json McpOperationCatalog() {
  return Json::array(
      {Op("system.status", "system", "GET", "/api/v1/health",
          "Controller health and component status."),
       Op("system.nodes", "system", "GET", "/api/v1/hostd/hosts",
          "Registered nodes and observed resources."),
       Op("system.dashboard", "system", "GET", "/api/v1/dashboard",
          "System summary."),
       Op("planes.list", "planes", "GET", "/api/v1/planes", "List planes."),
       Op("planes.read", "planes", "GET", "/api/v1/planes/{id}/dashboard",
          "Plane state and resources."),
       Op("planes.get", "planes", "GET", "/api/v1/planes/{id}",
          "Plane desired state (desired_state_v2): model, runtime engine, "
          "features and placement. Credentials are hidden."),
       Op("planes.update", "planes", "PATCH", "/api/v1/planes/{id}",
          "Change a plane with a JSON merge patch on desired_state_v2. Read "
          "planes.get first. Hidden credentials stay unchanged.",
          true, true),
       Op("planes.create", "planes", "POST", "/api/v1/planes",
          "Create a plane from a desired state.", true, true),
       Op("planes.start", "planes", "POST", "/api/v1/planes/{id}/start",
          "Start a plane.", true),
       Op("planes.stop", "planes", "POST", "/api/v1/planes/{id}/stop",
          "Stop a plane.", true),
       Op("planes.delete", "planes", "DELETE", "/api/v1/planes/{id}",
          "Delete an unused plane.", true),
       Op("models.list", "models", "GET", "/api/v1/model-library",
          "Models, sizes, quantization and storage references."),
       Op("models.jobs", "models", "GET", "/api/v1/model-library/jobs",
          "Model import and quantization jobs."),
       Op("models.jobs.stop", "models", "POST",
          "/api/v1/model-library/jobs/stop", "Stop a model job.", true, true),
       Op("models.jobs.resume", "models", "POST",
          "/api/v1/model-library/jobs/resume", "Resume a stopped model job.",
          true, true),
       Op("models.jobs.hide", "models", "POST",
          "/api/v1/model-library/jobs/hide",
          "Hide a finished model job from the list.", true, true),
       Op("models.huggingface.status", "models", "GET",
          "/api/v1/model-library/huggingface-auth",
          "Hugging Face account that NAIM uses for gated downloads. The token "
          "itself is never returned."),
       Op("models.download", "models", "POST", "/api/v1/model-library/download",
          "Import model files to managed storage.", true, true),
       Op("models.quantize", "models", "POST", "/api/v1/model-library/quantize",
          "Create a quantized model version.", true, true),
       Op("models.update", "models", "PATCH", "/api/v1/model-library",
          "Update model name, description and tags by model_id.", true, true,
          true),
       Op("models.delete", "models", "DELETE", "/api/v1/model-library",
          "Delete an unused model by model_id. Requires general deletion.",
          true, true),
       Op("models.deletion.status", "models", "POST",
          "/api/v1/model-library/deletion-status",
          "Read a checked model deletion receipt by run_id and plan_id.", false,
          true),
       Op("training.blocks", "training", "GET", "/api/v1/training/blocks",
          "Find graph block types. Filter by type before reading full "
          "schemas."),
       Op("training.plans", "training", "GET", "/api/v1/training/plans",
          "Reusable training plan generators."),
       Op("training.executors", "training", "GET", "/api/v1/training/executors",
          "Executor summaries. Use options.type=id and detail=true for one "
          "full manifest."),
       Op("training.resources", "training", "GET", "/api/v1/training/resources",
          "Available models, datasets, artifacts, nodes and storage."),
       Op("training.artifacts", "training", "GET", "/api/v1/training/artifacts",
          "Immutable training artifact versions and checked replicas."),
       Op("training.drafts", "training", "GET", "/api/v1/training/drafts",
          "Your MCP graph drafts."),
       Op("training.draft.read", "training", "GET",
          "/api/v1/training/drafts/{id}", "Read one graph draft."),
       Op("training.draft.create", "training", "POST",
          "/api/v1/training/drafts",
          "Create a graph draft with a GPU budget and storage node.", true,
          true),
       Op("training.plan.create", "training", "POST",
          "/api/v1/training/plans/{type}",
          "Create a graph from a registered plan generator.", true, true),
       Op("training.draft.update", "training", "PATCH",
          "/api/v1/training/drafts/{id}",
          "Update supplied draft fields at its current revision. Omitted "
          "fields are retained.",
          true, true, true),
       Op("training.validate", "training", "POST",
          "/api/v1/training/drafts/{id}/validate",
          "Check ports, parameters, storage and execution limits.", true, true,
          true),
       Op("training.start", "training", "POST",
          "/api/v1/training/drafts/{id}/start",
          "Start a checked graph at the saved revision.", true, true, true),
       Op("training.runs", "training", "GET", "/api/v1/training/runs",
          "Your training runs and current status."),
       Op("training.run.read", "training", "GET", "/api/v1/training/runs/{id}",
          "Run status, graph and stage summaries."),
       Op("training.budget.read", "training", "GET",
          "/api/v1/training/budgets/{id}",
          "Read an owned shared experiment budget. Use the run's "
          "experiment_budget_id, not its run id."),
       Op("training.budget.increase", "training", "PUT",
          "/api/v1/training/budgets/{id}",
          "Increase an owned experiment budget after explicit user approval. "
          "Does not change a run limit or the key allowance.",
          true, true),
       Op("training.results", "training", "GET",
          "/api/v1/training/runs/{id}/results",
          "Result summaries with detail_fields. Use detail=true and select for "
          "specific measurements or the full Model report."),
       Op("training.stop", "training", "POST",
          "/api/v1/training/runs/{id}/stop",
          "Stop a run and retain available results.", true),
       Op("training.resume", "training", "POST",
          "/api/v1/training/runs/{id}/resume",
          "Resume eligible work within the original key allowance.", true),
       Op("training.recover", "training", "POST",
          "/api/v1/training/runs/{id}/blocks/{action_id}/recover",
          "Recover an interrupted graph action.", true, true),
       Op("training.cleanup.plan", "training", "POST",
          "/api/v1/training/runs/{id}/cleanup/plan",
          "Preview extra model and checkpoint files after selecting "
          "keep_artifact_id.",
          true, true),
       Op("training.cleanup.execute", "training", "POST",
          "/api/v1/training/runs/{id}/cleanup/execute",
          "Execute or reconcile a checked cleanup plan_id.", true, true),
       Op("training.cleanup.status", "training", "POST",
          "/api/v1/training/runs/{id}/cleanup/status",
          "Read the checked cleanup receipt for plan_id.", false, true),
       Op("training.storage.nodes", "training", "GET",
          "/api/v1/training/runs/{id}/storage/status",
          "Disk capacity, safety reserves and measured node cache usage."),
       Op("training.storage.retention", "training", "GET",
          "/api/v1/training/runs/{id}/storage/retention",
          "Exact reasons for kept workspaces and the state of stuck releases."),
       Op("training.storage.plan", "training", "POST",
          "/api/v1/training/runs/{id}/storage/plan",
          "Preview checked local workspace cleanup. Canonical storage files "
          "are retained.",
          true, true),
       Op("training.storage.execute", "training", "POST",
          "/api/v1/training/runs/{id}/storage/execute",
          "Execute the previewed local workspace cleanup plan_id.", true, true),
       Op("storage.policy.read", "training", "GET",
          "/api/v1/training/storage/policy/{id}",
          "Read the node storage reserve and automatic cleanup policy."),
       Op("storage.policy.update", "training", "PUT",
          "/api/v1/training/storage/policy/{id}",
          "Set node storage reserves and automatic local cleanup. Requires "
          "administrator access.",
          true, true),
       Op("training.storage.cancel", "training", "POST",
          "/api/v1/training/runs/{id}/storage/cancel",
          "Stop local cleanup and retain its checked plan for recovery.", true,
          true),
       Op("training.storage.status", "training", "POST",
          "/api/v1/training/runs/{id}/storage/status",
          "Read the local cleanup plan and worker receipts.", false, true),
       Op("training.metrics", "training", "GET",
          "/api/v1/training/jobs/{id}/metrics", "Measured training progress."),
       Op("training.logs", "training", "GET", "/api/v1/training/jobs/{id}/logs",
          "A bounded page of job logs; use the returned cursor."),
       Op("training.events", "training", "GET",
          "/api/v1/training/jobs/{id}/events", "Job events after a cursor."),
       Op("storage.resources", "storage", "GET", "/api/v1/training/resources",
          "Datasets and storage nodes; no local path is required."),
       Op("storage.browse", "storage", "POST",
          "/api/v1/training/storage/browse",
          "Request a managed storage directory listing.", false, true),
       Op("storage.listing", "storage", "GET",
          "/api/v1/training/storage/browse/{id}",
          "Read a requested storage listing."),
       Op("knowledge.status", "knowledge", "GET",
          "/api/v1/knowledge-vault/status", "Knowledge Vault availability."),
       Op("knowledge.search", "knowledge", "POST",
          "/api/v1/knowledge-vault/search", "Search scoped knowledge.", false,
          true),
       Op("knowledge.context", "knowledge", "POST",
          "/api/v1/knowledge-vault/context",
          "Retrieve a bounded knowledge context.", false, true),
       Op("knowledge.graph.overview", "knowledge", "POST",
          "/api/v1/knowledge-vault/graph-overview",
          "Read a bounded knowledge graph.", false, true),
       Op("knowledge.graph.neighborhood", "knowledge", "POST",
          "/api/v1/knowledge-vault/graph-neighborhood",
          "Read authorized knowledge neighbors.", false, true),
       Op("knowledge.route", "knowledge", "POST",
          "/api/v1/knowledge-vault/query-route",
          "Plan scoped knowledge retrieval.", false, true),
       Op("knowledge.blocks", "knowledge", "GET",
          "/api/v1/knowledge-vault/blocks", "List knowledge blocks."),
       Op("knowledge.block.read", "knowledge", "GET",
          "/api/v1/knowledge-vault/blocks/{id}", "Read a knowledge block."),
       Op("knowledge.block.create", "knowledge", "POST",
          "/api/v1/knowledge-vault/blocks", "Create a knowledge block.", true,
          true),
       Op("knowledge.block.update", "knowledge", "PUT",
          "/api/v1/knowledge-vault/blocks/{id}", "Update a knowledge block.",
          true, true),
       Op("knowledge.block.delete", "knowledge", "DELETE",
          "/api/v1/knowledge-vault/blocks/{id}", "Delete a knowledge block.",
          true),
       Op("skills.list", "skills", "GET", "/api/v1/skills-factory",
          "List available skills."),
       Op("skills.read", "skills", "GET", "/api/v1/skills-factory/{id}",
          "Read one skill."),
       Op("skills.create", "skills", "POST", "/api/v1/skills-factory",
          "Create a skill without versions. Add content with "
          "skills.version.create.",
          true, true),
       Op("skills.update", "skills", "PATCH", "/api/v1/skills-factory/{id}",
          "Rename or move a skill. Content changes need a new version.", true,
          true),
       Op("skills.delete", "skills", "DELETE", "/api/v1/skills-factory/{id}",
          "Delete a skill and all of its versions.", true),
       Op("skills.version.read", "skills", "GET",
          "/api/v1/skills-factory/{id}/versions/{version}",
          "Read one version without package file contents."),
       Op("skills.version.create", "skills", "POST",
          "/api/v1/skills-factory/{id}/versions",
          "Create a draft version. It runs only after approval.", true, true),
       Op("skills.version.approve", "skills", "POST",
          "/api/v1/skills-factory/{id}/versions/{version}/approve",
          "Check and test a draft version. Passed: it becomes the current "
          "version. Failed: rejected with problems.",
          true),
       Op("skills.version.revoke", "skills", "POST",
          "/api/v1/skills-factory/{id}/versions/{version}/revoke",
          "Revoke an approved version. The skill goes back to its previous "
          "approved version.",
          true, true),
       Op("events.list", "events", "GET", "/api/v1/events",
          "System events after a cursor.")});
}
bool McpOperationAllowed(const Json &key, const Json &operation) {
  const bool manage = operation.at("manage");
  const std::string module = operation.at("module");
  if (!McpKeys::Allows(key, module, manage))
    return false;
  const std::string role = key.value("owner_role", std::string{});
  if (manage && role != "admin" &&
      !(module == "training" && role == "training_operator"))
    return false;
  if ((operation.at("id").get<std::string>().starts_with("training.cleanup.") ||
       operation.at("id") == "training.storage.plan" ||
       operation.at("id") == "training.storage.execute") &&
      key.value("model_delete", std::string("none")) == "none")
    return false;
  if (operation.at("id") == "models.delete" &&
      key.value("model_delete", std::string("none")) != "all")
    return false;
  return true;
}
HttpRequest McpOperationRequest(const Json &operation, const Json &arguments) {
  nlohmann::json_schema::json_validator validator;
  validator.set_root_schema(operation.at("input_schema"));
  validator.validate(arguments);
  HttpRequest request;
  request.method = operation.at("method");
  request.path = operation.at("path");
  for (const auto *field : {"id", "action_id", "type", "version"}) {
    const auto token = "{" + std::string(field) + "}";
    const auto position = request.path.find(token);
    if (position != std::string::npos)
      request.path.replace(position, token.size(),
                           arguments.at(field).get<std::string>());
  }
  if (arguments.contains("body"))
    request.body = arguments.at("body").dump();
  const auto query = arguments.value("query", Json::object());
  for (const auto &[key, value] : query.items()) {
    if (Sensitive(key))
      throw std::invalid_argument(
          "Credentials are not MCP operation parameters.");
    request.query_params[key] = value.get<std::string>();
  }
  request.headers["content-type"] = "application/json";
  return request;
}
Json McpCompactResult(const Json &value, const Json &options) {
  Json result = Redact(value);
  const auto query = options.value("query", std::string{});
  if (!query.empty()) {
    auto lower = [](std::string text) {
      std::transform(
          text.begin(), text.end(), text.begin(),
          [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
      return text;
    };
    const auto needle = lower(query);
    const auto filter = [&](Json &array) {
      array.erase(
          std::remove_if(
              array.begin(), array.end(),
              [&](const Json &item) {
                if (!item.is_object())
                  return true;
                for (const auto *field : {"id", "name", "label", "type",
                                          "format", "kind", "description",
                                          "usage_summary"})
                  if (item.contains(field) && item.at(field).is_string() &&
                      lower(item.at(field).get<std::string>()).find(needle) !=
                          std::string::npos)
                    return false;
                return true;
              }),
          array.end());
    };
    if (result.is_array())
      filter(result);
    else if (result.is_object())
      for (auto &[name, item] : result.items())
        if (item.is_array())
          filter(item);
  }

  if (options.contains("select")) {
    Json selected = Json::object();
    const auto fields = options.at("select");
    if (!fields.is_array() || fields.size() > 20)
      throw std::invalid_argument("Select up to 20 JSON pointer fields.");
    for (const auto &field : fields) {
      const auto path = field.get<std::string>();
      const Json::json_pointer pointer(path);
      if (result.contains(pointer))
        selected[path] = result.at(pointer);
    }
    result = std::move(selected);
  }
  const int limit = std::clamp(options.value("limit", 20), 1, 100);
  const int offset = options.value("offset", 0);
  if (offset < 0)
    throw std::invalid_argument("Use a nonnegative offset.");
  Json pages = Json::array();
  const auto page = [&](Json &array, const std::string &path) {
    const auto count = static_cast<int>(array.size());
    Json items = Json::array();
    for (int i = offset; i < count && i < offset + limit; ++i)
      items.push_back(array[i]);
    array = std::move(items);
    pages.push_back(
        {{"path", path},
         {"total", count},
         {"next_offset",
          offset + limit < count ? Json(offset + limit) : Json(nullptr)}});
  };
  if (result.is_array())
    page(result, "");
  else if (result.is_object()) {
    for (auto &[key, item] : result.items())
      if (item.is_array())
        page(item, (Json::json_pointer{} / key).to_string());
  }
  return {{"data", result}, {"pages", pages}};
}
} // namespace naim::controller
