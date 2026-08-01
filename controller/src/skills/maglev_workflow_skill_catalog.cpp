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
      {
          "maglev-text-output-with-reaction",
          "Maglev text output with reaction",
          "Add bounded avatar reaction markers to text for an avatar-capable Maglev surface.",
          "Use this skill for every user-facing answer sent to an avatar-capable Maglev surface. "
          "Start the answer with one reaction marker and add another marker only "
          "when the intended reaction changes. The canonical form is [reaction] followed by a "
          "non-empty text segment. Allowed reactions are neutral, friendly, happy, excited, "
          "thinking, concerned, sad, cry, surprised, serious, confused, angry, embarrassed, and "
          "agreeing. Use at most eight segments. Keep markers outside code spans, code blocks, "
          "links, and URLs. Do not explain the markers. Do not use firendly; use friendly. The "
          "Maglev Head removes markers before display, history, and speech, and passes the ordered "
          "reaction segments to avatar motion planning. If the answer has no clear emotional "
          "change, use [neutral].",
          {
              "text output with reaction",
              "reactive text output",
              "avatar reaction output",
              "reaction marker",
              "reaction segments",
              "avatar response emotion",
              "текстовый вывод с реакцией",
              "реакция в тексте",
              "маркер реакции",
              "эмоция аватара",
          },
      },
      {
          "maglev-avatar-motion-planning",
          "Maglev avatar motion planning",
          "Plan bounded semantic motion for the Maglev Inochi2D avatar.",
          "Use this skill for each Maglev answer that has an avatar surface. "
          "Return one JSON object that follows maglev.avatar.motion.v1. Use the "
          "current requestId and a strictly increasing sequence. Choose a state "
          "from idle, listening, thinking, working, awaiting_approval, speaking, "
          "success, or error. Preserve ordered reactionSegments from the Head as "
          "reactionCues in the plan. Choose reaction values only from neutral, friendly, "
          "happy, excited, thinking, concerned, sad, cry, surprised, serious, confused, "
          "angry, embarrassed, or agreeing. Use at most eight reaction cues. The first cue "
          "must start at zero. Set emotion to the reaction in the first cue. Cry is a "
          "bounded local expression; select it through a reaction cue and do not generate "
          "blink or mouth curves for it. "
          "Use only semantic parameter aliases present in the "
          "maglev.avatar.midori.capabilities.v1 Knowledge Vault block. Keep the "
          "duration at or below 12000 ms, use at most 24 curves, and use at most "
          "32 strictly ordered keyframes per curve. Keep values inside declared "
          "ranges and below declared velocity limits. A first keyframe at zero "
          "must use the declared neutral value. Use only parameters whose "
          "runtimeLayer is semantic. Leave blink, breath, gaze, and lip "
          "synchronization to their runtime layers. Do not write frame data or "
          "motion plans to the Knowledge Vault. If capability data is absent or "
          "uncertain, return a plan with no curves and the correct operational "
          "state.",
          {
              "avatar motion",
              "avatar gesture",
              "midori animation",
              "inochi2d motion",
              "maglev avatar",
              "motion plan",
              "semantic gesture",
              "анимация аватара",
              "жест аватара",
              "движение midori",
              "аватар maglev",
          },
      },
      {
          "maglev-avatar-motion-repair",
          "Maglev avatar motion repair",
          "Repair one rejected Maglev avatar motion plan without changing its intent.",
          "Use this skill only after maglev.avatar.motion.v1 validation rejects a "
          "motion plan. Read the validation errors and the active "
          "maglev.avatar.midori.capabilities.v1 block. Preserve requestId, sequence, "
          "state, reaction cues, and intended gesture when safe. Normalize unknown "
          "reactions to neutral; permitted reactions are neutral, friendly, happy, excited, "
          "thinking, concerned, sad, cry, surprised, serious, confused, angry, embarrassed, "
          "and agreeing. Preserve the order of Head-provided reactionSegments and use at "
          "most eight cues. Remove unknown aliases and remove blink or mouth "
          "curves from Cry because those parameters are runtime-owned. "
          "Clamp values to declared ranges. Reorder or remove invalid keyframes. "
          "Reduce motion speed to the declared velocity limit. Keep the repaired "
          "plan inside the duration, curve, and keyframe limits. Return only one "
          "repaired JSON object. Do not retry more than once. If safe repair is not "
          "possible, return a plan with no curves so the runtime fallback can run.",
          {
              "repair avatar motion",
              "motion validation error",
              "invalid avatar plan",
              "avatar motion repair",
              "исправить анимацию аватара",
              "ошибка плана анимации",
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
