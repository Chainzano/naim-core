#include "naim/runtime/office/office_reflection_executor.h"

#include <algorithm>
#include <exception>
#include <optional>
#include <string>

#include "naim/runtime/office/office_reflection_catalog.h"
#include "naim/runtime/office/office_text.h"

namespace naim::office {

using nlohmann::json;

OfficeReflectionExecutor::OfficeReflectionExecutor(OfficeStore& store,
                                                   OfficeReflectionTools& tools)
    : store_(store), tools_(tools) {}

void OfficeReflectionExecutor::Fail(const std::string& id, const std::string& error) {
  store_.CompleteAction(id, false, {{"error", Clip(error, 600)}}, "office");
}

void OfficeReflectionExecutor::Run(const json& action) {
  const auto id = action.at("id").get<std::string>();
  // Holds the action first: when the step cannot write its result (for
  // example a busy database), it runs again after kRetryMs.
  store_.DeferOfficeAction(id, action.value("executor_state", json()), kRetryMs);
  try {
    Step(action);
  } catch (const std::exception& error) {
    // A defect must not keep the action approved: the scheduler would run it
    // again at each tick.
    Fail(id, error.what());
  }
}

void OfficeReflectionExecutor::Step(const json& action) {
  const auto id = action.at("id").get<std::string>();
  const auto tool = action.at("tool").get<std::string>();
  if (tool == "naim_skill_fix") {
    RunSkillFix(action);
    return;
  }
  if (tool == OfficeReflectionCatalog::kResultPartTool) {
    RunResultPart(action);
    return;
  }
  auto arguments = action.value("arguments", json::object());
  if (!arguments.is_object()) {
    arguments = json::object();
  }
  const bool scan = tool == "naim_knowledge_scan";
  if (scan && !arguments.contains("after")) {
    if (const auto cursor = store_.MetaValue(kScanCursorKey); !cursor.empty()) {
      arguments["after"] = cursor;
    }
  }
  try {
    auto result = tools_.Run(tool, arguments);
    for (int page = 1; scan && page < kScanPages && result.value("ok", true) &&
                       !result.value("done", true) &&
                       result.value("without_relations", 0) == 0 &&
                       result.value("without_catalog", 0) == 0 &&
                       !result.value("next", std::string()).empty();
         ++page) {
      arguments["after"] = result.at("next");
      result = tools_.Run(tool, arguments);
    }
    if (scan && result.value("ok", true)) {
      // At the end of the vault the next scan starts again at the first record.
      store_.SetMetaValue(kScanCursorKey,
                          result.value("done", true) ? std::string()
                                                     : result.value("next", std::string()));
    }
    // A tool answers a refusal (for example an unknown record) with ok false.
    store_.CompleteAction(id, result.value("ok", true), result, "office");
  } catch (const std::exception& error) {
    Fail(id, error.what());
  }
}

json OfficeReflectionExecutor::ResultPart(const json& result, std::size_t offset) {
  const auto text = result.is_string() ? result.get<std::string>() : result.dump();
  offset = std::min(offset, text.size());
  while (offset < text.size() && (static_cast<unsigned char>(text[offset]) & 0xC0) == 0x80) {
    ++offset;
  }
  const auto part = naim::knowledge::ContextUtf8Prefix(text.substr(offset), kResultPartChars);
  json answer{{"ok", true}, {"offset", offset}, {"result_chars", text.size()}, {"text", part}};
  if (offset + part.size() < text.size()) {
    answer["next_offset"] = offset + part.size();
  }
  return answer;
}

void OfficeReflectionExecutor::RunResultPart(const json& action) {
  const auto id = action.at("id").get<std::string>();
  const auto arguments = action.value("arguments", json::object());
  auto source_id =
      arguments.is_object() ? arguments.value("action_id", std::string()) : std::string();
  const auto offset = arguments.is_object() ? arguments.value("offset", json(0)) : json(0);
  if (!offset.is_number_integer() || offset.get<long long>() < 0) {
    Fail(id, "The offset must be an integer of 0 or more.");
    return;
  }
  auto source = source_id.empty() ? std::nullopt : store_.Action(source_id);
  auto start = offset.get<std::size_t>();
  // A part of a part is a part of the source action from the same place.
  for (int depth = 0; depth < kMaxPartDepth && source &&
                      source->at("tool") == OfficeReflectionCatalog::kResultPartTool &&
                      source->at("task_id") == action.at("task_id");
       ++depth) {
    const auto part = source->value("result", json());
    if (!part.is_object() || !part.value("action_id", json()).is_string()) {
      break;
    }
    start += part.value("offset", std::size_t{0});
    source_id = part.at("action_id").get<std::string>();
    source = store_.Action(source_id);
  }
  // An agent reads only the results of its own task.
  if (!source || source->at("task_id") != action.at("task_id")) {
    Fail(id, "The task has no action '" + source_id + "'.");
    return;
  }
  auto answer = ResultPart(source->value("result", json()), start);
  answer["action_id"] = source_id;
  store_.CompleteAction(id, true, answer, "office");
}

void OfficeReflectionExecutor::RunSkillFix(const json& action) {
  const auto id = action.at("id").get<std::string>();
  const auto state = action.value("executor_state", json());
  if (!state.is_object() || !state.contains("job_id")) {
    try {
      const auto started = tools_.Run("naim_skill_fix", action.value("arguments", json::object()));
      if (!started.value("ok", true) || !started.value("job_id", json()).is_string()) {
        // The fix is not allowed or not possible; the reason goes to the agent.
        store_.CompleteAction(id, false, started, "office");
        return;
      }
      store_.DeferOfficeAction(
          id, {{"job_id", started.at("job_id")}, {"started_at", OfficeStore::NowMs()}, {"errors", 0}},
          kJobPollMs);
    } catch (const std::exception& error) {
      Fail(id, error.what());
    }
    return;
  }
  const auto started_at = state.value("started_at", action.at("created_at").get<std::int64_t>());
  if (OfficeStore::NowMs() - started_at > kJobWaitMs) {
    Fail(id, "The fix job " + state.value("job_id", std::string()) +
                 " did not end in time. Look at it again in a later check.");
    return;
  }
  json answer;
  try {
    answer = tools_.Run("naim_skill_job", {{"job_id", state.at("job_id")}});
  } catch (const std::exception& error) {
    // The controller can restart during a release; the job continues there.
    auto next = state;
    next["errors"] = state.value("errors", 0) + 1;
    if (next["errors"].get<int>() >= kMaxPollErrors) {
      Fail(id, std::string("The state of the fix job is not available: ") + error.what());
      return;
    }
    store_.DeferOfficeAction(id, next, kJobPollMs);
    return;
  }
  auto next = state;
  next["errors"] = 0;
  if (!answer.value("ok", true)) {
    // For example a job that the controller does not know.
    store_.CompleteAction(id, false, answer, "office");
    return;
  }
  if (!answer.value("done", false)) {
    store_.DeferOfficeAction(id, next, kJobPollMs);
    return;
  }
  const auto job = answer.value("job", json::object());
  store_.CompleteAction(id, job.value("status", std::string()) == "approved", job, "office");
}

}  // namespace naim::office
