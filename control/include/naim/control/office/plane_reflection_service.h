#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/control/office/plane_reflection_knowledge_transport.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"
#include "naim/state/models.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The tools of the office reflection of a plane (POST
// /api/v1/planes/<plane>/reflection, only from the office of the plane). The
// office runs them for its built-in reflection roles:
//
// - Knowledge Vault: scan the blocks of the plane for missing relations and
//   catalog entries, read a block, search, add a relation, add catalog hints.
//   A tool changes only these service fields, never the content of a block.
//   It sees only the blocks that the plane owns or selects, without protected
//   or private scopes.
// - SkillsFactory: list the skills of the plane with their recent run log,
//   inspect one skill (version, code, runs), and fix a skill: a background
//   skill creation job of the plane model makes a new version, and the skill
//   runner checks and tests it before approval. Only a skill that a model of
//   this plane created can change, like a model change of a skill.
//
// A tool answers {"ok": true, ...} or {"ok": false, "error", "message"}; the
// office gives the answer to the agent as the action result.
class PlaneReflectionService final {
 public:
  explicit PlaneReflectionService(const PlaneReflectionKnowledgeTransport& knowledge);

  // The request body is {"tool", "arguments"}. The caller has checked that the
  // office of `plane_name` sent it.
  ServiceResult Handle(const std::string& db_path, const std::string& plane_name,
                       const nlohmann::json& body) const;
  // Runs one tool. Throws std::invalid_argument for an unknown tool.
  nlohmann::json Run(const std::string& db_path, const naim::DesiredState& state,
                     const std::string& tool, const nlohmann::json& arguments) const;

  // The owner of the skill creation jobs of the office.
  static std::string JobOwner(const std::string& plane_name);

  static constexpr int kDefaultScanLimit = 10;
  static constexpr int kMaxScanLimit = 50;
  static constexpr int kDefaultSearchResults = 5;
  static constexpr int kMaxSearchResults = 10;
  static constexpr std::size_t kMaxQueryBytes = 1000;
  static constexpr std::size_t kSummaryChars = 400;
  // The relations that a read shows; a link check reads all of them.
  static constexpr std::size_t kMaxReadRelations = 30;
  static constexpr int kMaxHints = 12;
  static constexpr std::size_t kMaxHintChars = 64;
  static constexpr std::size_t kMaxBodyChars = 3000;
  static constexpr std::size_t kMaxFileChars = 12000;
  static constexpr std::size_t kMaxPackageChars = 40000;
  static constexpr std::size_t kMaxFindingsBytes = 4000;
  static constexpr std::size_t kMaxChangeBytes = 3000;
  static constexpr int kRecentCalls = 20;
  static constexpr std::size_t kInspectRuns = 10;
  static constexpr std::size_t kInspectJobs = 3;
  static constexpr int kLoadedJobs = 20;
  static constexpr std::size_t kErrorChars = 300;
  static constexpr std::size_t kSummaryLineChars = 200;

 private:
  nlohmann::json KnowledgeScan(const std::string& db_path, const naim::DesiredState& state,
                               const nlohmann::json& arguments) const;
  nlohmann::json KnowledgeRead(const std::string& db_path, const naim::DesiredState& state,
                               const nlohmann::json& arguments) const;
  nlohmann::json KnowledgeSearch(const std::string& db_path, const naim::DesiredState& state,
                                 const nlohmann::json& arguments) const;
  nlohmann::json KnowledgeLink(const std::string& db_path, const naim::DesiredState& state,
                               const nlohmann::json& arguments) const;
  nlohmann::json KnowledgeIndex(const std::string& db_path, const naim::DesiredState& state,
                                const nlohmann::json& arguments) const;
  nlohmann::json SkillList(naim::ControllerStore& store, const naim::DesiredState& state) const;
  nlohmann::json SkillInspect(naim::ControllerStore& store, const naim::DesiredState& state,
                              const nlohmann::json& arguments) const;
  nlohmann::json SkillFix(naim::ControllerStore& store, const naim::DesiredState& state,
                          const nlohmann::json& arguments) const;
  nlohmann::json SkillJob(naim::ControllerStore& store, const naim::DesiredState& state,
                          const nlohmann::json& arguments) const;

  // The block if the plane owns or selects it and no protected scope, private
  // visibility or deletion hides it; else nullopt.
  std::optional<nlohmann::json> VisibleBlock(const std::string& db_path,
                                             const naim::DesiredState& state,
                                             const std::string& block_id) const;
  // The relations of a block whose both blocks the plane sees, at most
  // `limit`: {relation_id, type, from_block_id, to_block_id}.
  nlohmann::json Relations(const std::string& db_path, const naim::DesiredState& state,
                           const std::string& block_id, std::size_t limit) const;
  // The code files of a program version in `card`, clipped to the budget.
  static void AddProgramFiles(naim::ControllerStore& store, const naim::SkillVersionRecord& version,
                              nlohmann::json* card);
  // The last reflection fix jobs of a skill.
  static nlohmann::json RecentJobs(naim::ControllerStore& store, const std::string& plane_name,
                                   const std::string& skill_id);
  // The block id rule of the reflection tools.
  static bool ValidBlockId(const std::string& block_id);
  // Parses a 2xx JSON object answer of the runtime; nullopt for another one.
  static std::optional<nlohmann::json> RuntimeAnswer(const HttpResponse& response);
  static nlohmann::json SelectedKnowledgeIds(const naim::DesiredState& state);
  // Why the office cannot change the skill, or empty.
  static std::string ChangeProblem(naim::ControllerStore& store, const std::string& plane_name,
                                   const std::string& skill_id, const std::string& kind);
  // The current version of a skill attached to the plane, or nullopt.
  static std::optional<naim::PlaneSkillCatalogRecord> AttachedSkill(
      naim::ControllerStore& store, const naim::DesiredState& state, const std::string& skill_id);
  // {total, failed, last_error} of the recent runs, and the runs.
  static nlohmann::json CallSummary(const std::vector<naim::SkillCallRecord>& calls);
  static nlohmann::json CallJson(const naim::SkillCallRecord& call);
  static nlohmann::json Error(const std::string& code, const std::string& message);
  static std::string Text(const nlohmann::json& arguments, const char* key);
  static std::string FirstLine(const std::string& text);
  // The JSON of a stored text, or `fallback` when the text is not JSON.
  static nlohmann::json ParseText(const std::string& text, nlohmann::json fallback);

  const PlaneReflectionKnowledgeTransport& knowledge_;
};

}  // namespace naim::controller
