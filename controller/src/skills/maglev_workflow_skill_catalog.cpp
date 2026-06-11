#include "skills/maglev_workflow_skills.h"

namespace naim::controller {

const std::vector<MaglevWorkflowSkillDefinition>&
MaglevWorkflowSkillCatalog::Definitions() {
  static const std::vector<MaglevWorkflowSkillDefinition> definitions{
      {
          "maglev-client-workflow",
          "Maglev client workflow",
          "Guide Maglev client users through dialog-first local workflow.",
          "Use this skill when the user asks how to work inside Maglev, which slash "
          "commands are available, or how to avoid leaving the dialog for normal "
          "actions. Treat the Maglev client as the user's primary workspace. Prefer "
          "dialog commands such as /auth, /skills, /skill-add, /skill-delete, "
          "/skill-use, /skill-clear, /client-sync, /kv, and /remember. Explain the "
          "shortest local-first path and avoid sending the user to controller UI or "
          "plane internals unless they ask for administration or recovery steps. "
          "Natural multi-step tasks such as health watch, incident investigation, "
          "CI triage, deployment observation, and website UX audit should enter "
          "AgentTask routing before convenience shortcuts. Use read-only internal "
          "evidence tools such as plane_observe, remote_observe, and ci_latest_triage "
          "when available. Treat natural shortcuts as subordinate local capabilities "
          "for narrow direct prompts, not as a competing top-level router for agentic "
          "tasks. "
          "For skill import, /skill-add requires a relative or absolute path to a "
          "skill JSON file; do not describe a pasted-JSON prompt flow unless the "
          "client explicitly implements one.",
          {
              "maglev workflow",
              "maglev client",
              "dialog command",
              "slash command",
              "inside dialog",
              "plane_observe",
              "remote_observe",
              "ci_latest_triage",
              "/auth",
              "/skills",
              "/skill-add",
              "/skill-delete",
              "/client-sync",
              "workflow maglev",
              "команды maglev",
              "внутри диалога",
              "слеш команды",
              "клиент maglev",
              "маглев workflow",
          },
      },
      {
          "maglev-client-knowledge-vault-local-first",
          "Maglev local Knowledge Vault",
          "Use Maglev's client-owned Knowledge Vault copy before remote plane APIs.",
          "Use this skill when the user asks to remember, recall, search, cite, "
          "delete, clean up, or reason over Knowledge Vault data from Maglev. The "
          "normal request-time path is local-first: use the client-owned SQLite "
          "Knowledge Vault projection and cite local knowledge_id or block_id when "
          "available. Plane-owned Knowledge Vault APIs are bootstrap, sync, and "
          "fallback channels. For read-only agent tasks, prefer the Maglev internal "
          "tools kv_status, kv_search, kv_graph, and kv_plane_export before proposing "
          "manual reconciliation. Use /remember for local writes, /kv status/search/"
          "graph/delete/cleanup for local inspection and maintenance, and "
          "/client-sync push or pull only when remote reconciliation is needed and "
          "the user explicitly approves the mutation or sync direction.",
          {
              "maglev knowledge vault",
              "local knowledge vault",
              "client-owned knowledge",
              "client owned knowledge",
              "local-first knowledge",
              "/remember",
              "/kv",
              "kv search",
              "kv status",
              "kv graph",
              "kv plane export",
              "kv_plane_export",
              "kv_search",
              "kv_status",
              "kv_graph",
              "knowledge citations",
              "local sqlite",
              "локальный knowledge vault",
              "локальная память",
              "запомни",
              "найди в памяти",
              "цитаты knowledge",
          },
      },
      {
          "maglev-client-skills-factory-workflow",
          "Maglev local skills workflow",
          "Manage Maglev skills through the client-owned runtime and dialog commands.",
          "Use this skill when the user asks to list, add, delete, select, clear, or "
          "inspect skills from Maglev. Prefer the client-owned skills copy during "
          "normal work. Use /skills to inspect local skills, /skill-add <path> to "
          "import a skill JSON file, /skill-delete <name-or-id> to remove one, "
          "/skill-use to pin a skill for the dialog, and /skill-clear to return to "
          "automatic skill resolution. /skill-add accepts a relative or absolute "
          "file path, not pasted JSON content. Treat the controller SkillsFactory "
          "as the canonical bootstrap and sync source, not as the request-time selector.",
          {
              "maglev skills",
              "local skills",
              "client-owned skills",
              "skill json",
              "add skill",
              "delete skill",
              "remove skill",
              "/skill-add",
              "/skill-delete",
              "/skill-use",
              "/skill-clear",
              "/skills-session",
              "добавить скилл",
              "удалить скилл",
              "локальные скиллы",
              "json скилла",
          },
      },
      {
          "maglev-client-sync-and-conflicts",
          "Maglev sync and conflicts",
          "Explain Maglev client sync, offline outbox, and conflict review behavior.",
          "Use this skill when the user asks about Maglev bootstrap, sync status, "
          "offline operation, outbox, conflicts, or why local state differs from the "
          "plane. Maglev should use local state immediately after activation. Plane "
          "sync pulls authorized Skills and Knowledge Vault data, pushes queued local "
          "writes when reachable, and keeps conflicts for review rather than silently "
          "overwriting remote changes. For read-only consistency checks, collect local "
          "status/search/graph evidence and compare it with kv_plane_export before "
          "suggesting /client-sync pull or push. Recommend /client-sync status before "
          "diagnosis and /client-sync pull or push only when the user wants reconciliation.",
          {
              "maglev sync",
              "client sync",
              "sync conflict",
              "offline outbox",
              "bootstrap maglev",
              "client runtime status",
              "/client-sync status",
              "/client-sync pull",
              "/client-sync push",
              "kv_plane_export",
              "consistency audit",
              "conflict review",
              "outbox",
              "синхронизация maglev",
              "конфликт синхронизации",
              "оффлайн очередь",
              "статус синхронизации",
          },
      },
      {
          "maglev-secure-browsing-local-runtime",
          "Maglev Secure Browsing",
          "Use Maglev's local isolated browsing runtime for web research.",
          "Use this skill when the user asks Maglev to search the web, fetch a page, "
          "summarize a URL, inspect a JavaScript-heavy page, or cite external web "
          "sources. Secure Browsing is a client-owned Maglev module, not a controller "
          "runtime container. Prefer local isolated browsing commands and artifacts; "
          "fall back to plane or controller channels only for bootstrap, policy, or "
          "recovery. For JS sites, use the render-capable isolated browsing path and "
          "report if the page requires login, blocks automation, or cannot be cited.",
          {
              "maglev secure browsing",
              "isolated browsing",
              "safe browsing",
              "web research",
              "search web",
              "fetch url",
              "javascript page",
              "render page",
              "x.com",
              "browser isolation",
              "безопасный браузинг",
              "поиск в интернете",
              "изолированный браузер",
              "js сайт",
          },
      },
      {
          "maglev-plane-voice-capability",
          "Maglev plane voice capability",
          "Route Maglev voice recognition through the plane-owned Voice Listener.",
          "Use this skill when the user asks about voice input, speech recognition, "
          "wake phrase behavior, ASR latency, microphone flow, or voice commands in "
          "Maglev. Voice recognition is a plane capability for maglev-service. The "
          "client should call the plane Voice Listener API when voice is enabled, "
          "surface clear status and errors in the dialog, and avoid describing a "
          "separate local ASR container as the normal architecture.",
          {
              "maglev voice",
              "voice command",
              "speech recognition",
              "asr",
              "voice listener",
              "wake phrase",
              "microphone",
              "распознавание речи",
              "голосовые команды",
              "voice module",
              "whisper",
          },
      },
      {
          "maglev-code-cicd-agent",
          "Maglev code and CI/CD agent",
          "Use Maglev as a coding assistant with CI/CD control and administration.",
          "Use this skill when the user asks Maglev to inspect a codebase, plan code "
          "changes, edit files, standardize code, run tests, inspect CI status, read "
          "CI logs, rerun or cancel jobs, plan deployments, or prepare rollback. "
          "Prefer dialog-first commands such as /code plan, /code edit, /code "
          "standardize, /code test, /ci status, /ci logs, /ci rerun, /ci cancel, "
          "/deploy status, /deploy plan, and /deploy rollback. Keep destructive "
          "or remote actions behind Maglev tool policy and explicit approval gates.",
          {
              "maglev code",
              "coding agent",
              "ci status",
              "ci logs",
              "ci/cd",
              "deploy plan",
              "rollback",
              "/code",
              "/ci",
              "/deploy",
              "standardize code",
              "run tests",
              "кодинг агент",
              "проверить ci",
              "деплой",
          },
      },
      {
          "maglev-cicd-triage-shared",
          "Maglev CI/CD triage",
          "Triage CI/CD runs through provider-neutral evidence before proposing recovery.",
          "Use this skill when the user asks Maglev to inspect CI, GitHub Actions, GitLab CI, "
          "local pipelines, failed jobs, skipped jobs, workflow logs, deployment gates, or "
          "recovery plans. Prefer read-only evidence collection first: run metadata, job IDs, "
          "step conclusions, failed-log excerpts, changed files, branch/head/base metadata, "
          "and local repository status. When Maglev exposes internal tools, prefer "
          "ci_latest_triage for this evidence before proposing mutation. Do not rerun, cancel, "
          "deploy, commit, or push without explicit approval. Treat skipped jobs as skipped, not failed. Separate primary "
          "build/test failures from secondary reporter/commenting failures. Summaries should "
          "include provider, run id, workflow, branch, commit, failed jobs, failing steps, "
          "relevant log excerpts, suspected files, safe next commands, and not-checked items.",
          {
              "ci triage",
              "ci failure",
              "failed ci",
              "github actions",
              "gitlab ci",
              "pipeline failure",
              "workflow logs",
              "failed job",
              "skipped job",
              "rerun ci",
              "cancel ci",
              "deployment gate",
              "recovery plan",
              "ci/cd triage",
              "ci_latest_triage",
              "проверить ci",
              "ошибка ci",
              "логи ci",
              "пайплайн",
              "github actions",
          },
      },
  };
  return definitions;
}

std::vector<std::string> MaglevWorkflowSkillCatalog::SkillIds() {
  std::vector<std::string> ids;
  for (const auto& definition : Definitions()) {
    ids.push_back(definition.id);
  }
  return ids;
}

void MaglevWorkflowSkillCatalog::EnsureRecords(naim::ControllerStore& store) {
  for (const auto& definition : Definitions()) {
    store.UpsertSkillsFactorySkill(naim::SkillsFactorySkillRecord{
        definition.id,
        definition.name,
        "maglev",
        definition.description,
        definition.content,
        definition.match_terms,
        false,
        "",
        "",
    });
  }
}

}  // namespace naim::controller
