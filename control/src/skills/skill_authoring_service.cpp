#include "naim/control/skills/skill_authoring_service.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <set>
#include <stdexcept>
#include <utility>

#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "naim/control/skills/skill_version_input.h"
#include "naim/control/skills/skills_factory_service.h"

namespace naim::controller {

namespace {

using nlohmann::json;
using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxSkillNameBytes = 160;
constexpr std::size_t kMaxTaskBytes = 8000;
constexpr std::size_t kMaxRevokeReasonBytes = 1000;
constexpr std::size_t kMaxNoticeNameBytes = 80;
// A running job whose updated_at is older than its time limit and this
// margin has stopped.
constexpr int kStaleJobMarginSeconds = 60;
// A job reads its status (cancel) at most this often.
constexpr auto kJobStatusInterval = std::chrono::seconds(1);

json ErrorContent(const std::string& code, const std::string& message) {
  return PlaneToolErrorContent(code, message);
}

json ParseJson(const std::string& text, json fallback) {
  return ParsePlaneToolJson(text, std::move(fallback));
}

// skillId is a string and extends is {skillId, version?} when they are given.
bool ValidSkillReferences(const json& arguments) {
  if (arguments.contains("skillId") && !arguments.at("skillId").is_string()) return false;
  if (!arguments.contains("extends") || arguments.at("extends").is_null()) return true;
  const auto& extends = arguments.at("extends");
  return extends.is_object() && extends.value("skillId", json()).is_string() &&
         (!extends.contains("version") || extends.at("version").is_number_integer());
}

// A skill name for the system prompt: no control characters, at most 80
// bytes, in quotes.
std::string QuotedName(const std::string& name) {
  std::string clean;
  for (const unsigned char ch : name) {
    if (ch < 0x20 || ch == 0x7f) {
      if (!clean.empty() && clean.back() != ' ') clean += ' ';
    } else {
      clean += ch == '"' ? '\'' : static_cast<char>(ch);
    }
  }
  return "\"" + TruncateUtf8(std::move(clean), kMaxNoticeNameBytes) + "\"";
}
bool IsNonEmptyText(const json& value, std::size_t max_bytes) {
  return value.is_string() && !value.get_ref<const std::string&>().empty() &&
         value.get_ref<const std::string&>().size() <= max_bytes;
}

std::string RandomId() {
  return naim::ComputeSha256Hex(naim::RandomTokenBase64(32)).substr(0, 32);
}

std::string OwnerText(const PlaneToolsScope& scope) {
  return scope.owner_user_id ? scope.owner_kind + ":" + std::to_string(*scope.owner_user_id)
                             : scope.owner_kind;
}

// The Latin letters of a Cyrillic letter (lower case), or null.
const char* CyrillicLatin(unsigned code) {
  static const char* const kRussian[] = {
      "a", "b", "v", "g", "d", "e", "zh", "z", "i", "y", "k", "l", "m", "n", "o", "p",
      "r", "s", "t", "u", "f", "kh", "ts", "ch", "sh", "shch", "", "y", "", "e", "yu", "ya"};
  if (code >= 0x410 && code <= 0x42F) code += 0x20;
  if (code >= 0x430 && code <= 0x44F) return kRussian[code - 0x430];
  switch (code) {
    case 0x401: case 0x451: return "e";
    case 0x404: case 0x454: return "ye";
    case 0x406: case 0x456: return "i";
    case 0x407: case 0x457: return "yi";
    case 0x490: case 0x491: return "g";
    default: return nullptr;
  }
}

// A program skill id from a skill name: lower-case ASCII words joined with
// '-'. Cyrillic letters become Latin letters. A name without such letters
// gets "skill-" and the start of its SHA-256, so that two names do not get
// the same id.
std::string SkillIdFromName(const std::string& name) {
  std::string base;
  const auto separate = [&] {
    if (!base.empty() && base.back() != '-') base += '-';
  };
  for (std::size_t index = 0; index < name.size(); ++index) {
    const auto ch = static_cast<unsigned char>(name[index]);
    if (ch < 0x80) {
      if (std::isalnum(ch)) {
        base += static_cast<char>(std::tolower(ch));
      } else {
        separate();
      }
      continue;
    }
    const char* latin = nullptr;
    if ((ch & 0xE0) == 0xC0 && index + 1 < name.size() &&
        (static_cast<unsigned char>(name[index + 1]) & 0xC0) == 0x80) {
      latin = CyrillicLatin(((ch & 0x1Fu) << 6) |
                            (static_cast<unsigned char>(name[index + 1]) & 0x3Fu));
    }
    if (latin != nullptr) {
      base += latin;
      ++index;
    } else {
      separate();
      while (index + 1 < name.size() &&
             (static_cast<unsigned char>(name[index + 1]) & 0xC0) == 0x80) {
        ++index;
      }
    }
  }
  while (!base.empty() && base.back() == '-') base.pop_back();
  if (base.empty()) return "skill-" + naim::ComputeSha256Hex(name).substr(0, 8);
  if (!std::isalpha(static_cast<unsigned char>(base.front()))) base = "skill-" + base;
  base = base.substr(0, 56);
  while (!base.empty() && base.back() == '-') base.pop_back();
  return base;
}

// The first free id `base`, `base-2`, `base-3`, ...
std::string FreeSkillId(naim::ControllerStore& store, const std::string& base) {
  std::string id = base;
  for (int number = 2; store.LoadSkillsFactorySkill(id); ++number) {
    id = base + "-" + std::to_string(number);
  }
  return id;
}

// The import name of a skill: "news-fresh" gives "news_fresh".
std::string SkillModuleName(std::string skill_id) {
  std::replace(skill_id.begin(), skill_id.end(), '-', '_');
  return skill_id;
}

json Problem(const std::string& check, const std::string& message) {
  return json{{"check", check}, {"path", ""}, {"line", 0}, {"message", message}};
}

std::string ReplyMessage(const PlaneToolsFactoryReply& reply) {
  if (reply.body.is_object() && reply.body.value("message", json()).is_string()) {
    return reply.body.at("message").get<std::string>();
  }
  return "SkillsFactory answered HTTP " + std::to_string(reply.status_code);
}

std::mutex& WakeMutex() {
  static std::mutex mutex;
  return mutex;
}

std::condition_variable_any& WakeSignal() {
  static std::condition_variable_any signal;
  return signal;
}

std::uint64_t& WakeGeneration() {
  static std::uint64_t generation = 0;
  return generation;
}

}  // namespace

namespace {

// The rules of a program package for skill_draft: the same in a response and
// in a background job.
constexpr const char* kProgramRules = R"rules(skill_draft fields:
- skillId: a-z, 0-9 and '-', starts with a letter, at most 64 characters. Choose it in the first draft and keep it in every later draft of the same skill.
- name: a short name.
- usage: Markdown, at most 4 KB, with the four heading lines "## When to use", "## Arguments", "## Result" and "## Limits", each followed by text.
- entrypoint: "module:Class", for example "skill:WordCountSkill" for the class WordCountSkill in the file skill.py of the package root.
- inputSchema and outputSchema: JSON Schema objects with "type": "object". The data of the result must match outputSchema.
- effects: the effects that the code uses: none, read, write, network, device. A child declares all effects of its parent.
- ctxGroups: the ctx groups that the code uses: files, devices, ui, knowledge, http, service; [] when the code uses only ctx.now and ctx.random. A child declares all groups of its parent. The controller runs a skill with files, devices or ui on the device of the user when the device can run it.
- egress: only with ctx.http (effect network, group http), and then required: the public GET URLs that the code reads, 1 to 4 templates [{"method": "GET", "url": "https://<exact host>/<path>?<query>", "args": {"<name>": {"maxChars": 1..200}}}]. A place {name} fills one whole path part or one whole query value; the code puts there only words (letters, digits, spaces, - . , '), encoded with urllib.parse.quote(value, safe=""). Example: [{"method": "GET", "url": "https://wttr.in/{place}?format=j1", "args": {"place": {"maxChars": 100}}}]. The owner approves these reads once on a device; other URLs stay closed, and the tests may read only URLs that match a template.
- extends: {"skillId", "version"} of the parent, or no field.
- files: [{"path", "content"}]: the module of the entrypoint and at least one test file "tests/test_<name>.py" with unittest tests.

Python rules (Python 3.13):
- The class inherits naim_skill.Skill or the class of the parent. Import the parent as "from skills.<parent id with '_' for '-'>.<module> import <Class>".
- The class sets skill_id = "<skillId>" (the same text as the skillId field) and effects = frozenset({...}) (the same effects as the effects field).
- Override execute(self, args, ctx) -> dict. Optional: validate(self, args) -> question text or None, summarize(self, data) -> one line. Do not override run.
- Use only ctx for files, knowledge, web pages, devices and applications: ctx.files.list(grant_id, path), ctx.files.read_text(grant_id, path), ctx.files.read_bytes(grant_id, path, offset=0, length=None), ctx.files.write_text(grant_id, path, text), ctx.knowledge.search(query, limit), ctx.knowledge.read(block_id), ctx.knowledge.put(key, value, title=None, expires_in_seconds=None), ctx.knowledge.get(key), ctx.knowledge.delete(key), ctx.http.get(url) (returns {url, finalUrl, contentType, title, text, truncated} with no status code; a failed read raises ContextError; a test page is {"text": ...} or {"error": "fetch_failed"}), ctx.service.get(name, path, params) (a read-only JSON service of the plane; effect read, group service), ctx.devices.command(device_id, command, arguments), ctx.ui.action(name, arguments), ctx.now(), ctx.random(), ctx.progress(stage, percent), ctx.log(message).
- Allowed modules: abc, base64, bisect, calendar, collections, copy, csv, dataclasses, datetime, decimal, difflib, enum, fractions, functools, hashlib, heapq, html, io, itertools, json, math, numbers, re, statistics, string, struct, textwrap, typing, unicodedata, zlib, zoneinfo, and the libraries jsonschema, numpy, openpyxl, pandas, pydantic, pypdf, dateutil, docx. The tests can also use unittest and naim_skill.testing.
- Not allowed: open, eval, exec, getattr, setattr, global state, private attributes, the clock and random values outside ctx.
- In the tests, import the skill as "from skills.<skillId with '_' for '-'>.<module> import <Class>", make a context with naim_skill.testing.context_for(<Class>, files={...}, knowledge=[...], http={...}, services={name: lambda path, params: answer}) and call <Class>().run(args, ctx). The result has .status ("ok", "error" or "needs_input") and .data.
- A rejected draft gives the problems, the test report and the violation text. Fix the cause and send the whole draft again.

A complete draft (skill_draft arguments):
{"skillId": "word-count", "name": "Word count",
 "usage": "## When to use\nCount the words of a text.\n## Arguments\ntext: the text.\n## Result\nwords: the number of words.\n## Limits\nPlain text only.\n",
 "entrypoint": "skill:WordCountSkill",
 "inputSchema": {"type": "object", "required": ["text"], "properties": {"text": {"type": "string"}}},
 "outputSchema": {"type": "object", "required": ["words"], "properties": {"words": {"type": "integer"}}},
 "effects": ["none"], "ctxGroups": [],
 "files": [{"path": "skill.py", "content": "from naim_skill import Skill\n\n\nclass WordCountSkill(Skill):\n    skill_id = \"word-count\"\n    effects = frozenset({\"none\"})\n\n    def execute(self, args, ctx):\n        return {\"words\": len(args[\"text\"].split())}\n"},
           {"path": "tests/test_skill.py", "content": "import unittest\n\nfrom naim_skill.testing import context_for\nfrom skills.word_count.skill import WordCountSkill\n\n\nclass WordCountTests(unittest.TestCase):\n    def test_count(self):\n        result = WordCountSkill().run({\"text\": \"a b c\"}, context_for(WordCountSkill))\n        self.assertEqual(result.status, \"ok\")\n        self.assertEqual(result.data, {\"words\": 3})\n"}]})rules";

}  // namespace

std::string SkillAuthoringBackgroundOnlyInstruction(bool notice) {
  return std::string("You can create a program skill when a task needs a new program: "
                     "call skill_create_background with the task and a new skillId (a-z, "
                     "0-9 and '-'), tell the user this id and answer without waiting. ") +
         (notice ? "A later answer in this conversation gets the result of the job; do "
                   "not promise another notice. "
                 : "No later answer gets the result of the job; do not promise a notice. ") +
         "Call skill_revoke to stop your use of a version of a skill that a model "
         "created in this plane when its results are wrong.";
}

std::string SkillAuthoringInstruction(bool background) {
  if (!background) {
    return std::string(
               "You can create a program skill when a task needs a new program. Call "
               "skill_draft with the package; the controller checks and tests it in a sandbox "
               "and approves it only when all checks and tests pass. You have at most 5 drafts "
               "for one skill in one response. When the creation can take long, call "
               "skill_create_background and answer the user without waiting. When the user "
               "asks to create a skill and use it, create it with skill_draft and call it with "
               "skill_run after the approval. Call skill_revoke to stop your use of a version "
               "of a skill that a model created in this plane when its results are wrong. Other "
               "models can still use it. Only skills that a model created in this plane can get "
               "new versions.\n\n") +
           kProgramRules;
  }
  return std::string(R"rules(You create one NAIM program skill for this plane. Do not talk to a user. Only create the skill.

Steps:
1. Read the task. If a program skill of this plane fits as the parent, call skill_read with includePackage to get its code.
2. Write the package and call skill_draft. The controller runs the static checks and the tests in a sandbox.
3. If the draft is rejected, read the problems and the test report, fix the code and call skill_draft again with the same skillId. You have at most 5 drafts.
4. When a draft is approved, stop and write one line about the skill.

)rules") + kProgramRules;
}

void AddSkillPackage(naim::ControllerStore& store, const naim::SkillVersionRecord& version,
                     json* card) {
  (*card)["entrypoint"] = version.entrypoint;
  (*card)["outputSchema"] = ParseJson(version.output_schema_json, json::object());
  (*card)["limits"] = ParseJson(version.limits_json, json::object());
  (*card)["extends"] = version.extends ? json{{"skillId", version.extends->skill_id},
                                              {"version", version.extends->version}}
                                       : json(nullptr);
  json files = json::array();
  const auto blob = store.LoadSkillPackage(version.package_sha256);
  if (blob) {
    for (const auto& file : ParseJson(blob->content, json::object()).value("files", json::array())) {
      const auto encoded = file.value("contentBase64", std::string{});
      const auto bytes = naim::DecodeBytesBase64(encoded);
      std::string text(bytes.begin(), bytes.end());
      json item{{"path", file.value("path", std::string{})}};
      try {
        // A text file is returned as text, another file as base64.
        (void)json(text).dump();
        item["content"] = std::move(text);
      } catch (const json::exception&) {
        item["contentBase64"] = encoded;
      }
      files.push_back(std::move(item));
    }
  }
  (*card)["files"] = std::move(files);
}

bool IsModelSkillOfPlane(naim::ControllerStore& store, const std::string& skill_id,
                         const std::string& plane_name) {
  const auto versions = store.LoadSkillVersions(skill_id);
  if (versions.empty()) return false;
  const auto author = ParseJson(versions.front().author_json, json::object());
  if (!author.is_object()) return false;
  const auto created_in = author.value("createdIn", std::string{});
  return (created_in == "reply" || created_in == "background") &&
         author.value("plane", std::string{}) == plane_name;
}

std::string ModelSkillChangeProblem(naim::ControllerStore& store, const std::string& skill_id,
                                    const std::string& plane_name) {
  if (!IsModelSkillOfPlane(store, skill_id, plane_name)) {
    return "Skill '" + skill_id + "' was not created by a model in this plane";
  }
  // A new current version would also reach the other planes and the child
  // skills of the operator.
  for (const auto& state : store.LoadDesiredStates()) {
    if (state.plane_name == plane_name || !state.skills) continue;
    const auto& ids = state.skills->factory_skill_ids;
    if (std::find(ids.begin(), ids.end(), skill_id) != ids.end()) {
      return "Skill '" + skill_id + "' is also attached to another plane";
    }
  }
  std::set<std::string> children;
  for (const auto& version : store.LoadAllSkillVersions()) {
    if (version.skill_id != skill_id && version.extends && version.extends->skill_id == skill_id) {
      children.insert(version.skill_id);
    }
  }
  for (const auto& child : children) {
    if (!IsModelSkillOfPlane(store, child, plane_name)) {
      return "Skill '" + child + "', which a model did not create in this plane, extends skill '" +
             skill_id + "'";
    }
  }
  return {};
}

// A skill that a model of `plane` created and that never had an approved
// version: a later creation with the same name continues it.
bool UnfinishedModelSkill(naim::ControllerStore& store, const std::string& skill_id,
                          const std::string& plane) {
  for (const auto& version : store.LoadSkillVersions(skill_id)) {
    if (version.review_status == "approved" || version.review_status == "revoked") {
      return false;
    }
  }
  return ModelSkillChangeProblem(store, skill_id, plane).empty();
}

std::optional<std::vector<std::string>> CurrentAuthoringPolicy(naim::ControllerStore& store,
                                                               const std::string& plane_name) {
  const auto state = store.LoadDesiredState(plane_name);
  if (!state || !state->skills || !state->skills->enabled || !state->skills->programs_enabled ||
      !state->skills->model_authoring_enabled) {
    return std::nullopt;
  }
  return state->skills->model_authoring_allowed_effects;
}

json PlaneToolsLoop::DraftSkill(const json& arguments) {
  auto& authoring = *tools_->authoring();
  const auto& scope = tools_->scope();
  const auto& plane = scope.desired_state.plane_name;
  naim::ControllerStore store(scope.db_path);
  store.Initialize();
  const auto policy = CurrentAuthoringPolicy(store, plane);
  if (!policy) {
    return ErrorContent("authoring_disabled", "This plane does not let the model create skills");
  }
  if (authoring.Stopped()) {
    return ErrorContent("authoring_stopped",
                        "The skill creation was cancelled or reached its time limit");
  }
  if (tools_->background() && authoring.approved) {
    return ErrorContent("authoring_finished", "This job has already created its skill");
  }
  if (authoring.drafts >= (tools_->background() ? kMaxAuthoringAttempts
                                                  : kMaxAuthoringDraftsPerResponse)) {
    auto content = ErrorContent("authoring_attempts_exhausted",
                                tools_->background() ? "This job has used all 5 drafts"
                                                     : "This response has used all its drafts");
    content["attemptsLeft"] = 0;
    return content;
  }
  if (!tools_->backends().factory) {
    return ErrorContent("authoring_unavailable", "SkillsFactory is not available");
  }
  if (!arguments.is_object() ||
      !IsNonEmptyText(arguments.value("name", json()), kMaxSkillNameBytes) ||
      !ValidSkillReferences(arguments) || !arguments.value("files", json()).is_array()) {
    return ErrorContent("invalid_arguments",
                        "skill_draft needs name, files and the version fields; skillId is a "
                        "string and extends is {skillId, version?}");
  }
  const auto name = arguments.at("name").get<std::string>();
  std::string skill_id;
  if (!authoring.job_skill_id.empty()) {
    // The job announced its skill id to the user: each draft uses it.
    skill_id = authoring.job_skill_id;
  } else if (arguments.contains("skillId")) {
    skill_id = arguments.at("skillId").get<std::string>();
  } else if (const auto known = authoring.skill_by_name.find(name);
             known != authoring.skill_by_name.end()) {
    skill_id = known->second;
  } else {
    skill_id = SkillIdFromName(name);
    // The code of the draft names its skill id and imports. A silent other
    // id makes them wrong, so the model sends the id itself. This costs
    // no draft. A skill that a model of this plane left without an
    // approved version (for example in a failed job) gets the new draft.
    if (store.LoadSkillsFactorySkill(skill_id) &&
        !UnfinishedModelSkill(store, skill_id, plane)) {
      const auto free_id = FreeSkillId(store, skill_id);
      auto content = ErrorContent(
          "skill_id_taken",
          "The skill id '" + skill_id + "' is taken. Send the draft again with skillId '" +
              free_id + "' (or another free id), the same id in skill_id, and the test "
              "import \"from skills." + SkillModuleName(free_id) + ".<module> import <Class>\"");
      content["freeSkillId"] = free_id;
      return content;
    }
  }
  const bool new_skill = !store.LoadSkillsFactorySkill(skill_id).has_value();
  // The plane gets the skill and its automatic binding only at its first
  // approval. Later versions keep the binding and the attachment that the
  // operator set.
  bool first_approval = true;
  for (const auto& version : store.LoadSkillVersions(skill_id)) {
    if (version.review_status == "approved" || version.review_status == "revoked") {
      first_approval = false;
    }
  }
  if (new_skill && !IsProgramSkillId(skill_id)) {
    return ErrorContent("invalid_arguments",
                        "skillId uses a-z, 0-9 and '-', starts with a letter and has at most 64 "
                        "characters");
  }
  if (!new_skill) {
    if (const auto problem = ModelSkillChangeProblem(store, skill_id, plane); !problem.empty()) {
      return ErrorContent("not_allowed", problem + ". Choose another skillId.");
    }
  }
  auto& attempts = authoring.attempts[skill_id];
  if (attempts >= kMaxAuthoringAttempts) {
    auto content = ErrorContent("authoring_attempts_exhausted",
                                "This creation has used all 5 drafts of skill '" + skill_id + "'");
    content["skillId"] = skill_id;
    content["attempt"] = attempts;
    content["attemptsLeft"] = 0;
    return content;
  }
  ++attempts;
  ++authoring.drafts;
  authoring.skill_by_name[name] = skill_id;

  json result{{"status", "rejected"},
              {"skillId", skill_id},
              {"name", name},
              {"version", nullptr},
              {"attempt", attempts},
              {"attemptsLeft", kMaxAuthoringAttempts - attempts},
              {"problems", json::array()},
              {"tests", {{"total", 0}, {"failed", 0}, {"report", ""}, {"violation", ""},
                         {"error", ""}}},
              {"runnable", false},
              {"missingEffects", json::array()}};
  const auto report = [&](const std::string& stage) {
    if (!progress_) return;
    // A lost status line must not stop the creation.
    try {
      progress_(json{{"phase", "skill_authoring"},
                     {"skillId", skill_id},
                     {"version", result.at("version")},
                     {"stage", stage},
                     {"attempt", attempts}});
    } catch (const std::exception&) {
    }
  };
  const auto reject = [&](json problems) {
    result["problems"] = std::move(problems);
    authoring.last_result = result;
    report("rejected");
    return result;
  };

  json extends(nullptr);
  if (arguments.contains("extends") && !arguments.at("extends").is_null()) {
    const auto parent_id = arguments.at("extends").at("skillId").get<std::string>();
    const auto* parent = tools_->FindSkill(parent_id);
    if (parent == nullptr || parent->kind != "program") {
      return reject(json::array({Problem(
          "hierarchy", "The parent '" + parent_id + "' is not a program skill of this plane")}));
    }
    extends = json{{"skillId", parent_id},
                   {"version", arguments.at("extends").value("version", parent->current_version)}};
  }
  json files = json::array();
  for (const auto& file : arguments.at("files")) {
    if (!file.is_object() || !file.value("path", json()).is_string() ||
        !file.value("content", json()).is_string()) {
      return reject(json::array({Problem("input", "files items are {path, content} texts")}));
    }
    const auto& content = file.at("content").get_ref<const std::string&>();
    files.push_back({{"path", file.at("path")},
                     {"contentBase64", naim::EncodeBytesBase64(std::vector<unsigned char>(
                                           content.begin(), content.end()))}});
  }
  json author{{"createdIn", authoring.created_in},
              {"plane", plane},
              {"model", tools_->model()},
              {"session", !authoring.session_id.empty()       ? authoring.session_id
                          : !tools_->job_session_id().empty() ? tools_->job_session_id()
                                                              : scope.session_id},
              {"owner", OwnerText(scope)}};
  if (!authoring.job_id.empty()) author["jobId"] = authoring.job_id;
  json payload{{"kind", "program"}, {"package", {{"files", files}}}, {"author", author}};
  for (const auto* key :
       {"usage", "entrypoint", "inputSchema", "outputSchema", "effects", "ctxGroups", "limits",
        "egress"}) {
    if (arguments.contains(key)) payload[key] = arguments.at(key);
  }
  if (!extends.is_null()) payload["extends"] = extends;
  std::vector<std::string> effects;
  try {
    // The rules of the version input, before a skill record is made.
    const auto parsed = ParseSkillVersionInput(payload, skill_id, 1, "");
    for (const auto& effect : parsed.record.effects) {
      if (effect != "none") effects.push_back(effect);
    }
  } catch (const std::exception& error) {
    return reject(json::array({Problem("input", error.what())}));
  }

  const auto& factory = tools_->backends().factory;
  const std::string skill_path = std::string(kSkillsFactoryApiRoot) + "/" + skill_id;
  if (new_skill) {
    const auto created = factory(scope.db_path, "POST", kSkillsFactoryApiRoot,
                                 json{{"id", skill_id},
                                      {"name", name},
                                      {"group_path", "model/" + plane}});
    if (created.status_code != 200) {
      return reject(json::array({Problem("input", ReplyMessage(created))}));
    }
  }
  const auto draft = factory(scope.db_path, "POST", skill_path + "/versions", payload);
  if (draft.status_code != 200 || !draft.body.is_object() ||
      !draft.body.value("version", json()).is_number_integer()) {
    // A new skill without a version cannot get one later: it is not a
    // model skill of the plane yet.
    if (new_skill) (void)factory(scope.db_path, "DELETE", skill_path, json(nullptr));
    return reject(json::array({Problem("input", ReplyMessage(draft))}));
  }
  const int version = draft.body.at("version").get<int>();
  ++authoring.versions;
  result["version"] = version;
  report("checks");
  const auto review = factory(scope.db_path, "POST",
                              skill_path + "/versions/" + std::to_string(version) + "/approve",
                              json{{"plane", plane}});
  if (review.status_code == 503) {
    // A runner fault is not a failed draft.
    --attempts;
    --authoring.drafts;
    authoring.last_error = "runner_unavailable: " + ReplyMessage(review);
    auto content = ErrorContent("runner_unavailable", ReplyMessage(review));
    content["skillId"] = skill_id;
    content["version"] = version;
    return content;
  }
  if (review.status_code != 200 || !review.body.is_object()) {
    return reject(json::array({Problem("review", ReplyMessage(review))}));
  }
  const auto checks = review.body.value("review", json::object()).value("checks", json::array());
  const auto tests = review.body.value("tests", json::object());
  if (tests.is_object() && !tests.empty()) {
    // The violation and the error say why a package did not load or run,
    // for example a wrong skill_id.
    result["tests"] = {{"total", tests.value("total", 0)},
                       {"failed", tests.value("failed", 0)},
                       {"report", tests.value("report", std::string{})},
                       {"violation", tests.value("violation", std::string{})},
                       {"error", tests.value("error", std::string{})}};
    report("tests");
  }
  const auto& review_status = review.body.value("review", json::object());
  if (review_status.value("status", std::string{}) != "approved") {
    auto problems = review_status.value("problems", json::array());
    if (!problems.is_array()) problems = json::array();
    if (problems.empty()) {
      problems.push_back(Problem(checks.empty() ? "checks" : "tests",
                                 review_status.value("reason", std::string("review failed"))));
    }
    return reject(std::move(problems));
  }

  // Approved: at the first approval the plane gets the skill with the
  // effects that the policy allows; the operator allows the rest in the
  // binding.
  result["status"] = "approved";
  if (first_approval) {
    std::vector<std::string> automatic;
    for (const auto& effect : effects) {
      if (std::find(policy->begin(), policy->end(), effect) != policy->end()) {
        automatic.push_back(effect);
      }
    }
    try {
      if (!tools_->backends().attach) {
        throw std::runtime_error("the plane catalog is not available");
      }
      tools_->backends().attach(scope.db_path, plane, skill_id, automatic);
    } catch (const std::exception& error) {
      result["attachError"] = error.what();
    }
  }
  const auto state = store.LoadDesiredState(plane);
  const bool attached = state && state->skills &&
                        std::find(state->skills->factory_skill_ids.begin(),
                                  state->skills->factory_skill_ids.end(),
                                  skill_id) != state->skills->factory_skill_ids.end();
  const auto binding = store.LoadPlaneSkillBinding(plane, skill_id);
  std::vector<std::string> allowed;
  if (attached && binding) allowed = binding->allowed_effects;
  json missing = json::array();
  for (const auto& effect : effects) {
    if (std::find(allowed.begin(), allowed.end(), effect) == allowed.end()) {
      missing.push_back(effect);
    }
  }
  result["missingEffects"] = missing;
  result["runnable"] = attached && missing.empty() && (!binding || binding->enabled);
  if (attached) {
    PlaneTools::Skill skill{skill_id, name, version,
                            UsageSummary(arguments.value("usage", std::string{})), allowed};
    std::erase_if(authoring.created, [&](const auto& item) { return item.id == skill_id; });
    authoring.created.push_back(std::move(skill));
  }
  authoring.approved = true;
  authoring.last_result = result;
  report("approved");
  return result;
}

json PlaneToolsLoop::RevokeSkill(const json& arguments) const {
  const auto& scope = tools_->scope();
  const auto& plane = scope.desired_state.plane_name;
  naim::ControllerStore store(scope.db_path);
  store.Initialize();
  if (!CurrentAuthoringPolicy(store, plane)) {
    return ErrorContent("authoring_disabled", "This plane does not let the model create skills");
  }
  if (!arguments.is_object() || !arguments.value("skillId", json()).is_string() ||
      !arguments.value("version", json()).is_number_integer() ||
      arguments.at("version").get<int>() < 1 ||
      !IsNonEmptyText(arguments.value("reason", json()), kMaxRevokeReasonBytes)) {
    return ErrorContent("invalid_arguments",
                        "skill_revoke needs skillId, version and a reason of at most 1000 bytes");
  }
  const auto skill_id = arguments.at("skillId").get<std::string>();
  const int version = arguments.at("version").get<int>();
  // The block has an effect only on this model, so the skill can also be in
  // another plane or have a child skill of the operator.
  if (!IsModelSkillOfPlane(store, skill_id, plane)) {
    return ErrorContent("not_allowed",
                        "Skill '" + skill_id + "' was not created by a model in this plane");
  }
  const auto record = store.LoadSkillVersion(skill_id, version);
  if (!record || record->review_status != "approved") {
    return ErrorContent("version_not_approved", "Version " + std::to_string(version) +
                                                    " of skill '" + skill_id +
                                                    "' is not approved");
  }
  store.BlockSkillVersionForModel({scope.model_plane, skill_id, version,
                                   "model: " + arguments.at("reason").get<std::string>(), ""});
  return json{{"status", "blocked"}, {"skillId", skill_id}, {"version", version}};
}

json PlaneToolsLoop::CreateInBackground(const json& arguments) const {
  const auto& scope = tools_->scope();
  const auto& plane = scope.desired_state.plane_name;
  naim::ControllerStore store(scope.db_path);
  store.Initialize();
  if (!CurrentAuthoringPolicy(store, plane)) {
    return ErrorContent("authoring_disabled", "This plane does not let the model create skills");
  }
  if (!arguments.is_object() || !IsNonEmptyText(arguments.value("task", json()), kMaxTaskBytes) ||
      !ValidSkillReferences(arguments)) {
    return ErrorContent("invalid_arguments",
                        "skill_create_background needs a task of at most 8000 bytes; skillId is "
                        "a string and extends is {skillId, version?}");
  }
  // The answer tells the user the id, and each draft of the job uses it.
  if (!arguments.contains("skillId")) {
    return ErrorContent("invalid_arguments",
                        "skill_create_background needs skillId: a new id (a-z, 0-9 and '-', "
                        "starts with a letter) or a skill that a model of this plane "
                        "created");
  }
  // Anonymous requests share one owner: nobody could read or cancel the job
  // as its owner.
  if (scope.owner_kind == "anonymous") {
    return ErrorContent("owner_required", "A background skill creation needs an owner");
  }
  naim::SkillAuthoringJobRecord job;
  job.id = RandomId();
  job.plane_name = plane;
  job.owner_kind = scope.owner_kind;
  job.owner_user_id = scope.owner_user_id;
  job.session_id = tools_->job_session_id();
  job.task = arguments.at("task").get<std::string>();
  job.skill_id = arguments.at("skillId").get<std::string>();
  if (store.LoadSkillsFactorySkill(job.skill_id)) {
    if (const auto problem = ModelSkillChangeProblem(store, job.skill_id, plane);
        !problem.empty()) {
      return ErrorContent("not_allowed", problem);
    }
  } else if (!IsProgramSkillId(job.skill_id)) {
    return ErrorContent("invalid_arguments", "skillId is not a program skill id");
  }
  if (arguments.contains("extends") && !arguments.at("extends").is_null()) {
    const auto& extends = arguments.at("extends");
    const auto* parent_skill = tools_->FindSkill(extends.at("skillId").get<std::string>());
    if (parent_skill == nullptr || parent_skill->kind != "program") {
      return ErrorContent("parent_unavailable", "The parent is not a program skill of this plane");
    }
    json parent{{"skillId", extends.at("skillId")}};
    if (extends.contains("version")) parent["version"] = extends.at("version");
    job.extends_json = parent.dump();
  }
  const auto refused = store.InsertSkillAuthoringJob(job, kMaxOpenSkillAuthoringJobsPerOwner,
                                                     kMaxOpenSkillAuthoringJobsPerPlane);
  if (!refused.empty()) {
    return ErrorContent("job_limit",
                        refused == "owner_limit"
                            ? "The owner has 2 open skill creation jobs in this plane"
                            : "The plane has 20 open skill creation jobs");
  }
  NotifySkillAuthoringWorkers();
  return json{{"jobId", job.id}, {"status", "queued"}, {"skillId", job.skill_id}};
}

std::string SkillAuthoringJobTask(const naim::SkillAuthoringJobRecord& job) {
  std::string text = "Task: " + job.task;
  if (!job.skill_id.empty()) {
    text += "\nThe skill id is \"" + job.skill_id +
            "\": send it as skillId in each skill_draft, set skill_id = \"" + job.skill_id +
            "\" in the skill class and import the skill in the tests from skills." +
            SkillModuleName(job.skill_id) + ".";
  }
  const auto extends = ParseJson(job.extends_json, json(nullptr));
  if (extends.is_object() && extends.value("skillId", json()).is_string()) {
    text += "\nExtend the skill \"" + extends.at("skillId").get<std::string>() + "\"";
    if (extends.contains("version")) text += " version " + extends.at("version").dump();
    text += ".";
  }
  return text;
}

json SkillAuthoringJobJson(const naim::SkillAuthoringJobRecord& job) {
  return json{{"jobId", job.id},
              {"plane", job.plane_name},
              {"status", job.status},
              {"task", job.task},
              {"skillId", job.skill_id.empty() ? json(nullptr) : json(job.skill_id)},
              {"extends", ParseJson(job.extends_json, json(nullptr))},
              {"attempts", job.attempts},
              {"result", ParseJson(job.result_json, json::object())},
              {"notified", job.notified},
              {"createdAt", job.created_at},
              {"updatedAt", job.updated_at}};
}

json SkillAuthoringNotice(const naim::SkillAuthoringJobRecord& job) {
  const auto result = ParseJson(job.result_json, json::object());
  const auto field = [&](const char* key) {
    return result.is_object() && result.contains(key) ? result.at(key) : json(nullptr);
  };
  json notice{{"jobId", job.id},
              {"status", job.status},
              {"skillId", field("skillId")},
              {"version", field("version")},
              {"name", field("name")},
              {"runnable", result.is_object() && result.value("runnable", false)}};
  if (job.status == "rejected") {
    notice["problems"] = field("problems").is_array() ? field("problems") : json::array();
  } else if (job.status == "failed" || job.status == "cancelled") {
    notice["problems"] = json::array({Problem(
        "job", result.is_object() ? result.value("message", job.status) : job.status)});
  }
  return notice;
}

std::string SkillAuthoringNoticeLine(const naim::SkillAuthoringJobRecord& job) {
  const auto notice = SkillAuthoringNotice(job);
  std::string text = "Background skill creation finished: ";
  if (notice.at("skillId").is_string()) {
    text += QuotedName(notice.at("name").is_string() ? notice.at("name").get<std::string>()
                                                     : notice.at("skillId").get<std::string>()) +
            " (" + notice.at("skillId").get<std::string>();
    if (notice.at("version").is_number_integer()) text += " v" + notice.at("version").dump();
    text += ") ";
  } else {
    text += "job " + job.id + " ";
  }
  return text + job.status;
}

bool CancelSkillAuthoringJob(naim::ControllerStore& store, const std::string& job_id) {
  return store.CancelSkillAuthoringJob(
      job_id, json{{"error", "cancelled"}, {"message", "The job was cancelled"}}.dump());
}

json LoadSkillAuthoringNotices(naim::ControllerStore& store, const std::string& plane_name,
                               const std::string& owner_kind,
                               const std::optional<int>& owner_user_id,
                               const std::string& session_id, std::string* lines) {
  json notices = json::array();
  // Anonymous requests have no jobs.
  if (owner_kind == "anonymous") return notices;
  for (const auto& job :
       store.LoadSkillAuthoringNotices(plane_name, owner_kind, owner_user_id, session_id)) {
    notices.push_back(SkillAuthoringNotice(job));
    *lines += (lines->empty() ? "" : "\n") + SkillAuthoringNoticeLine(job);
  }
  return notices;
}

void MarkSkillAuthoringNoticesDelivered(const std::string& db_path, const json& notices) {
  if (!notices.is_array() || notices.empty()) return;
  std::vector<std::string> ids;
  for (const auto& notice : notices) {
    if (notice.value("jobId", json()).is_string()) ids.push_back(notice.at("jobId"));
  }
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    store.MarkSkillAuthoringJobsNotified(ids);
  } catch (const std::exception& error) {
    // The next response reports the jobs again.
    std::cerr << "[naim-controller] skill creation notices: " << error.what() << "\n";
  }
}

bool SkillAuthoring::Stopped() {
  if (cancelled_ || (stopping != nullptr && stopping->load()) || TimedOut()) return true;
  if (still_running) {
    const auto now = Clock::now();
    if (now - checked_ >= kJobStatusInterval) {
      checked_ = now;
      cancelled_ = !still_running();
    }
  }
  return cancelled_;
}

void NotifySkillAuthoringWorkers() {
  {
    std::lock_guard lock(WakeMutex());
    ++WakeGeneration();
  }
  WakeSignal().notify_all();
}

int SkillAuthoringWorkerCount() {
  const char* value = std::getenv("NAIM_SKILL_AUTHORING_WORKERS");
  if (value == nullptr || *value == '\0') return 1;
  const int count = std::atoi(value);
  return std::clamp(count, 0, 8);
}

SkillAuthoringWorker::SkillAuthoringWorker(std::string db_path, SkillAuthoringJobRunner runner,
                                           int threads, int job_seconds)
    : db_path_(std::move(db_path)),
      runner_(std::move(runner)),
      threads_(threads),
      job_seconds_(job_seconds) {}

SkillAuthoringWorker::~SkillAuthoringWorker() { Stop(); }

void SkillAuthoringWorker::Start() {
  SweepStaleJobs();
  for (int index = 0; index < threads_; ++index) {
    workers_.emplace_back([this](std::stop_token stop) {
      while (!stop.stop_requested()) {
        std::uint64_t generation = 0;
        {
          std::lock_guard lock(WakeMutex());
          generation = WakeGeneration();
        }
        bool ran = false;
        try {
          SweepStaleJobs();
          ran = RunOne();
        } catch (const std::exception& error) {
          std::cerr << "[naim-controller] skill creation job: " << error.what() << "\n";
        }
        if (ran) continue;
        std::unique_lock lock(WakeMutex());
        WakeSignal().wait_for(lock, stop, std::chrono::seconds(5),
                              [&] { return WakeGeneration() != generation; });
      }
    });
  }
}

void SkillAuthoringWorker::SweepStaleJobs() const {
  naim::ControllerStore store(db_path_);
  store.Initialize();
  // A running job updates its row at least once per model round; a row older
  // than the time limit belongs to a controller that stopped.
  const int interrupted = store.FailStaleSkillAuthoringJobs(
      job_seconds_ + kStaleJobMarginSeconds,
      json{{"error", "interrupted"}, {"message", "The controller stopped while the job was running"}}
          .dump());
  if (interrupted > 0) std::cout << "skill_authoring_jobs_interrupted=" << interrupted << '\n';
}

void SkillAuthoringWorker::Stop() {
  if (workers_.empty()) return;
  stopping_ = true;
  for (auto& worker : workers_) worker.request_stop();
  WakeSignal().notify_all();
  workers_.clear();
}

bool SkillAuthoringWorker::RunOne() {
  naim::ControllerStore store(db_path_);
  store.Initialize();
  auto job = store.ClaimQueuedSkillAuthoringJob();
  if (!job) return false;
  auto authoring = std::make_shared<SkillAuthoring>();
  authoring->created_in = "background";
  authoring->job_id = job->id;
  authoring->session_id = job->session_id;
  authoring->job_skill_id = job->skill_id;
  authoring->deadline = Clock::now() + std::chrono::seconds(job_seconds_);
  authoring->stopping = &stopping_;
  // The touch also shows that the job is alive (SweepStaleJobs).
  authoring->still_running = [&store, id = job->id] { return store.TouchSkillAuthoringJob(id); };
  std::string failure;
  try {
    runner_(*job, authoring);
  } catch (const InteractionUpstreamHttpError& error) {
    // The code of the model error tells the owner why the job stopped.
    failure = std::string(error.what()) + " (" + error.code() + ": " + error.user_message() + ")";
  } catch (const std::exception& error) {
    failure = error.what();
  }
  auto finished = *job;
  // The attempts of a job are its drafts that became versions; a draft that
  // the input rules refused made no version.
  finished.attempts = authoring->versions;
  // An approved draft or 5 failed drafts decide the job.
  const bool decided = authoring->approved || authoring->drafts >= kMaxAuthoringAttempts;
  // A job that the controller stop ended before a decision stays running;
  // the stale rule marks it interrupted.
  if (stopping_ && !decided) return true;
  json result;
  if (authoring->approved) {
    finished.status = "approved";
    result = authoring->last_result;
  } else if (decided) {
    finished.status = "rejected";
    result = authoring->last_result;
  } else if (authoring->TimedOut()) {
    finished.status = "failed";
    result = json{{"error", "time_limit"}, {"message", "The job reached its time limit"}};
  } else if (!failure.empty()) {
    // An upstream model error or a cancel ends the job; its drafts did not
    // decide it.
    finished.status = "failed";
    result = json{{"error", "job_failed"}, {"message", failure}};
  } else if (authoring->drafts > 0) {
    finished.status = "rejected";
    result = authoring->last_result;
  } else {
    finished.status = "failed";
    result = authoring->last_error.empty()
                 ? json{{"error", "no_draft"}, {"message", "The model made no draft"}}
                 : json{{"error", "job_failed"}, {"message", authoring->last_error}};
  }
  if (finished.status == "failed" && authoring->drafts > 0) {
    result["lastDraft"] = authoring->last_result;
  }
  if (!authoring->approved && !authoring->model_end.is_null()) {
    result["modelEnd"] = authoring->model_end;
  }
  finished.result_json = result.dump();
  // A cancelled job keeps its status and gets the result of a draft that
  // was approved before the cancel took effect.
  if (!store.UpdateSkillAuthoringJob(finished, "running") && authoring->approved) {
    finished.status = "cancelled";
    store.UpdateSkillAuthoringJob(finished, "cancelled");
  }
  return true;
}

}  // namespace naim::controller
