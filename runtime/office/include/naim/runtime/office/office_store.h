#pragma once

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/runtime/office/office_config.h"
#include "naim/runtime/office/office_database.h"
#include "naim/runtime/office/office_roster_request.h"
#include "naim/runtime/runtime_status.h"

namespace naim::office {

// A task that an agent took from the board. Each write of the runner names
// the lease; a write with a lost lease changes nothing.
struct OfficeLease {
  nlohmann::json task;
  nlohmann::json agent;
  std::string lease_id;
};

struct OfficeMessageResult {
  bool delivered = false;
  std::string reason;
};

// The office state of one plane in SQLite: roles, agents, goals, tasks with
// leases, mailboxes, actions, approvals, and the event stream. The event
// stream is also the shared log. All methods are thread-safe.
//
// Task states: waiting (dependencies or role approval), ready, leased,
// waiting_action, waiting_answer, done, failed, blocked, cancelled.
// Goal states: planning, running, waiting_approval (a pending approval of
// the user), merging, needs_input, done, failed,
// cancelled. Agent states: idle, working, waiting, stopped.
class OfficeStore final {
 public:
  explicit OfficeStore(const std::filesystem::path& db_path);

  OfficeStore(const OfficeStore&) = delete;
  OfficeStore& operator=(const OfficeStore&) = delete;

  static std::int64_t NowMs();

  // Writes the base and configured roles as approved roles. A runtime number
  // of agents of a role stays while the configured number does not change.
  void SyncRoles(const std::vector<OfficeConfig::Role>& catalog);
  // Keeps the agents of the roles with a fixed number of agents and one
  // universal agent for each `office.agents` entry without a role: starts the
  // missing agents and removes the free extra agents. Also removes the free
  // agents of roles that the office does not have now, and, when the office
  // has universal agents, the free agents on demand. A free universal agent
  // goes back to the universal role.
  void ReconcileAgents();
  // Writes the `office.agents` entries. A new or changed text waits for the
  // model again (state pending) and brings back a removed entry; the profile
  // of an unchanged text stays. An entry whose text the office API changed
  // keeps that text; a change of the overrides only does not stop the
  // configured text. The profiles of runtime agents stay.
  void SyncProfiles(const std::vector<OfficeConfig::AgentEntry>& entries);
  // The next entry that waits for the model: slot, role, text, attempts.
  std::optional<nlohmann::json> NextProfileJob();
  // Writes the profile of the entry if its text did not change since the job.
  void SetProfile(int slot, const std::string& text, const nlohmann::json& profile);
  // The model could not interpret the entry. After `max_attempts` the entry
  // is failed; the agent then uses the raw text.
  void FailProfile(int slot, const std::string& text, const std::string& error,
                   int max_attempts, std::int64_t retry_ms);
  // The newest goal whose card waits for the model: id, text and its first
  // tasks (title, goal). A goal gets a card job when it comes in. A card that
  // waits longer than `max_age_ms` is failed first.
  std::optional<nlohmann::json> NextCardJob(std::int64_t max_age_ms);
  // Writes the card (title, summary) of the goal.
  void SetCard(const std::string& goal_id, const nlohmann::json& card);
  // The model could not write the card. After `max_attempts` the card is
  // failed; the views then show the goal text.
  void FailCard(const std::string& goal_id, const std::string& error, int max_attempts,
                std::int64_t retry_ms);
  // Returns leased tasks to the board and sets working agents idle.
  void RecoverAfterRestart();

  nlohmann::json Roles();
  std::optional<nlohmann::json> Role(const std::string& name);
  // A role from the orchestrator: it waits for approval before first use.
  void ProposeRole(const std::string& goal_id, const std::string& name,
                   const std::string& prompt, const std::vector<std::string>& tools);

  // `result_schema`: null or the JSON schema of the result. `tasks`: an empty
  // array, or the tasks of the goal in the AddTasks format; then the goal
  // starts without the plan of the orchestrator.
  // `owner` and `origin_ref` (optional, at most 128 characters) let the
  // client map the goal to its user and to its own record.
  nlohmann::json CreateGoal(const std::string& text, const std::string& origin,
                            const nlohmann::json& result_schema = nullptr,
                            const nlohmann::json& tasks = nlohmann::json::array(),
                            const std::string& owner = std::string(),
                            const std::string& origin_ref = std::string());
  std::optional<nlohmann::json> Goal(const std::string& id);
  nlohmann::json Goals(int limit);
  // A goal set to running waits (waiting_approval) while it has a pending
  // approval.
  void SetGoalState(const std::string& id, const std::string& state,
                    const std::optional<std::string>& result = std::nullopt);
  void CountGoalFailure(const std::string& id, int max_failures);
  void NextGoalRound(const std::string& id);
  // The orchestrator forwards a question of a task to the user.
  void AskUser(const std::string& goal_id, const std::string& task_id,
               const std::string& question);
  bool AnswerGoal(const std::string& goal_id, const std::string& text);
  // A question older than `max_age_ms` gets a typed "no answer": the task
  // goes on without the answer. It returns the number of such questions.
  int ExpireQuestions(std::int64_t max_age_ms);
  // `reason`: user, age_limit or expired (goals.cancel_reason).
  bool CancelGoal(const std::string& id, const std::string& reason = "user");
  // Cancels the open goals older than `max_age_ms`. Returns their number. The
  // reflection goals have their own age limit (OfficeReflection).
  int CancelOldGoals(std::int64_t max_age_ms);
  // Removes at most `limit` ended goals that did not change for `keep_ms`,
  // the oldest first, with their tasks, actions, messages and approvals. The
  // newest goal of each origin stays: the reflection reads it for its
  // schedule. Returns the number of removed goals.
  int PruneEndedGoals(std::int64_t keep_ms, int limit);
  // The newest goal of `origin`: id, state, created_at.
  std::optional<nlohmann::json> LastGoalOfOrigin(const std::string& origin);
  // Adds tokens. Returns false and fails the goal when the budget is spent.
  bool AddGoalTokens(const std::string& goal_id, std::int64_t tokens, std::int64_t budget);

  // `tasks`: objects with key, title, goal, acceptance, role, depends_on.
  void AddTasks(const std::string& goal_id, const nlohmann::json& tasks);
  // Moves tasks whose wait ended to ready and cancels tasks that cannot run.
  void RefreshTasks();
  std::optional<OfficeLease> LeaseNextTask(int max_agents, int lease_seconds);
  bool RenewLease(const std::string& task_id, const std::string& lease_id, int lease_seconds);
  bool HoldsLease(const std::string& task_id, const std::string& lease_id);
  // Adds a turn to the task history. A turn that only reads parts of action
  // results with naim_result_part (`part_read`) counts in `part_turns` up to
  // kMaxPartTurns, and not in the turn budget of the task.
  bool RecordTurn(const std::string& task_id, const std::string& lease_id,
                  const nlohmann::json& entry, bool part_read = false);
  // Ends the lease with a new task state and frees or parks the agent.
  bool FinishLease(const std::string& task_id, const std::string& lease_id,
                   const std::string& state, const std::string& result = {});
  // Returns expired goal task leases to the board, fails expired application
  // leases, and cancels application tasks that their application stopped
  // waiting for.
  int ReapExpiredLeases();
  std::optional<nlohmann::json> Task(const std::string& id);

  // An application task: an application (for example SampleApp) asks for a turn
  // of a role. The task board gives it to an agent by role priority; the
  // agent sits in the infer room while the application runs its own model
  // call. The office keeps no content and no result of the call, only a
  // short reason of the end.
  // Throws std::invalid_argument when the role is not an approved role.
  nlohmann::json CreateAppTask(const std::string& role, const std::string& title,
                               const std::string& origin);
  // The application task after the lease or after `wait_ms`. A call also
  // shows that the application still waits.
  std::optional<nlohmann::json> WaitAppTask(const std::string& id, int wait_ms);
  bool FinishAppTask(const std::string& id, const std::string& lease_id, bool ok,
                     const std::string& reason);
  // Cancels a ready or leased application task and frees its agent.
  bool CancelAppTask(const std::string& id);
  // The application tasks that are ready or leased.
  nlohmann::json AppTasks();
  int LeasedAppTasks();
  // The counts of the task board: open tasks (`todo`: ready or waiting,
  // `doing`: leased) and the tasks done in the last 24 hours (`done`). The
  // office state lists only the tasks of open goals, so the board cannot count
  // the done tasks from that list.
  nlohmann::json TaskCounts();

  nlohmann::json Agents();
  std::optional<nlohmann::json> Agent(const std::string& id);

  // The roster at runtime: agents that the office API adds, changes and
  // removes without a restart of the plane. A runtime agent has a profile
  // slot from kFirstRuntimeSlot on; the `office.agents` entries keep their
  // slots.
  //
  // A new universal agent (empty role) or a new agent of a role with fixed
  // agents; for such a role the number of its agents grows by one. Starts
  // the agent in the same transaction. Returns the slot and the role of the
  // new profile and the agent that got the slot (null when no agent got
  // it). Returns nullopt when the office has kMaxRosterAgents agents and
  // runtime profiles without an agent. Throws std::invalid_argument for any
  // other role.
  std::optional<nlohmann::json> AddAgent(const OfficeRosterRequest& request);
  // A new text (the model interprets it again) and/or new overrides of the
  // profile of an agent. Returns nullopt when there is no such agent. Throws
  // std::invalid_argument when the agent has no profile slot.
  std::optional<nlohmann::json> UpdateAgent(const std::string& id,
                                            const OfficeRosterRequest& request);
  // Removes an agent at once. Its leased goal tasks go back to the board, its
  // leased application tasks fail, and its waiting tasks lose their owner, so
  // another agent continues them. The profile of an `office.agents` entry
  // stays as removed (the entry does not start an agent again until its
  // configured text changes, also when the office API changed its text); the
  // profile of a runtime agent goes. A role with fixed
  // agents keeps one agent less. Returns false when there is no such agent.
  bool RemoveAgent(const std::string& id);

  // The runtime limit overrides: an object of limit names and values.
  nlohmann::json LimitOverrides();
  // Writes the given overrides (`max_active_workers`, `max_open_goals`); a
  // null value removes an override. Throws std::invalid_argument for an
  // unknown limit or a value out of range; then nothing changes.
  void SetLimitOverrides(const nlohmann::json& overrides);
  // The number of goals that are not done, failed or cancelled.
  int OpenGoals();
  void SetAgentRoom(const std::string& id, const std::string& room);
  void AddAgentTokens(const std::string& id, std::int64_t tokens);
  void SetOrchestrator(const std::string& state, const std::string& room,
                       const std::string& goal_id);
  nlohmann::json Orchestrator();
  // The counts of agents, pending approvals, open questions and active goals,
  // and the oldest pending approvals and open questions. The risk of an
  // approval comes from `config`; without it each approval has high risk.
  naim::OfficeRuntimeSummary Summary(const OfficeConfig* config = nullptr);

  // A direct message. It goes into the mailbox of the recipient and into
  // the shared log in one transaction. A message loop between two agents
  // blocks their tasks. A sender that is not an agent of the office (it was
  // removed) sends nothing.
  OfficeMessageResult PostMessage(const std::string& goal_id, const std::string& task_id,
                                  const std::string& sender, const std::string& recipient,
                                  const std::string& kind, const std::string& text,
                                  const OfficeConfig::Limits& limits);
  // Unread messages of an agent; they become read.
  nlohmann::json TakeMailbox(const std::string& agent_id);
  // Questions of workers to the orchestrator.
  void MarkQuestionsAnswered(const std::string& task_id);

  // Returns null and writes nothing when `agent_id` is not an agent of the
  // office (it was removed). The executor of the action is `office` for a
  // built-in reflection tool, else `app`.
  nlohmann::json CreateAction(const nlohmann::json& task, const std::string& agent_id,
                              const std::string& tool, const std::string& effect,
                              const nlohmann::json& arguments, const std::string& state,
                              const std::string& reason, const std::string& policy);
  // The `approved` list has only the actions that the applications run.
  nlohmann::json Actions(const std::string& state, int limit);
  std::optional<nlohmann::json> Action(const std::string& id);
  nlohmann::json TaskActions(const std::string& task_id);
  // True while an action of the task waits for a decision or for its run.
  bool HasOpenActions(const std::string& task_id);
  // Completes an approved action of `executor` (app or office).
  bool CompleteAction(const std::string& id, bool ok, const nlohmann::json& result,
                      const std::string& executor);
  // The approved office action that is due first.
  std::optional<nlohmann::json> NextOfficeAction();
  // Keeps the state of a running office action and runs it again after
  // `delay_ms`.
  void DeferOfficeAction(const std::string& id, const nlohmann::json& executor_state,
                         std::int64_t delay_ms);
  void SetActionState(const std::string& id, const std::string& state, const std::string& reason,
                      const std::string& policy = {});
  void CountActionFailure(const std::string& id);
  // Approved actions that no application ran in `max_age_ms` fail.
  int ExpireActions(std::int64_t max_age_ms);

  nlohmann::json CreateApproval(const std::string& kind, const std::string& ref_id,
                                const std::string& goal_id, const std::string& summary,
                                const std::string& check_reason);
  nlohmann::json Approvals(bool pending_only);
  // `decided_by`: the principal that the controller checked (for example
  // user:<id> or service:<id>), empty when the request had none.
  nlohmann::json DecideApproval(const std::string& id, const std::string& decision,
                                const std::string& decided_by = std::string());
  // A pending approval older than `max_age_ms` gets the state expired; its
  // action is refused and its role is not given. It returns the number.
  int ExpireApprovals(std::int64_t max_age_ms);

  // The next orchestrator job: check (dangerous action), question, plan, or
  // merge.
  std::optional<nlohmann::json> NextOrchestratorJob();

  nlohmann::json Events(std::int64_t after, int limit);
  std::int64_t LastSeq();
  // The oldest kept event, 0 when there is none. A client that resumes after
  // a sequence before FirstSeq() - 1 lost events (gap).
  std::int64_t FirstSeq();
  // Waits until an event after `after` exists or the time ends.
  void WaitForEvents(std::int64_t after, int wait_ms);
  nlohmann::json Log(int limit);
  void Note(const std::string& kind, const nlohmann::json& payload);
  // A value of the office meta table; empty when there is none.
  std::string MetaValue(const std::string& key);
  void SetMetaValue(const std::string& key, const std::string& value);

  // An application task in the state ready that no call saw in this time is
  // cancelled.
  static constexpr std::int64_t kAppTaskWaitTimeoutMs = 60000;
  // The largest arguments of an inbox item in the runtime summary, in bytes.
  static constexpr std::size_t kInboxArgumentsLimit = 2000;
  // The first profile slot of an agent that the office API adds.
  static constexpr int kFirstRuntimeSlot = 1000;
  // The office API adds no agent when the office has this number of agents
  // (the largest `office.limits.max_agents` of the desired state).
  static constexpr int kMaxRosterAgents = 32;
  // An ended goal stays this time, then PruneEndedGoals removes it. A busy
  // office (SampleApp) ends about 5000 goals a day, about 160 MiB.
  static constexpr std::int64_t kEndedGoalKeepMs = 3LL * 24 * 60 * 60 * 1000;
  static constexpr int kPruneBatch = 500;
  // The part reads of a task that do not count in its turn budget.
  static constexpr int kMaxPartTurns = 12;
  // The stored result of an action, and its copy in the event for the views.
  static constexpr std::size_t kMaxActionResultChars = 200000;
  static constexpr std::size_t kMaxEventResultChars = 16000;
  // The ranges of the runtime limit overrides.
  static constexpr int kMaxActiveWorkersOverride = 16;
  static constexpr int kMaxOpenGoalsOverride = 500;

 private:
  void InitializeSchema();
  void AddColumnIfMissing(const std::string& table, const std::string& column,
                          const std::string& definition);
  template <typename Body>
  auto Transaction(Body&& body);
  std::int64_t AppendEventLocked(const std::string& kind, const nlohmann::json& payload);
  void SetTaskStateLocked(const nlohmann::json& task, const std::string& state,
                          const std::string& result = {});
  void SetAgentLocked(const std::string& id, const std::string& state,
                      const std::optional<std::string>& task_id, const std::string& room);
  void FailGoalLocked(const std::string& id, const std::string& reason);
  bool CancelGoalLocked(const std::string& id, const std::string& reason);
  // waiting_approval while the goal has a pending approval, else running.
  std::string ResumedGoalStateLocked(const std::string& goal_id);
  // A running goal with a new pending approval waits for it.
  void MarkGoalWaitingLocked(const std::string& goal_id);
  // A waiting goal without pending approvals runs again.
  void ResumeGoalAfterApprovalLocked(const std::string& goal_id);
  // Ends a pending approval: approved, rejected or expired.
  void SettleApprovalLocked(const nlohmann::json& approval, const std::string& state,
                            const std::string& decided_by);
  // Gives the text to the task that asked the question of the goal and
  // lets the goal go on. `marker` goes into the goal event.
  void ResolveQuestionLocked(const nlohmann::json& goal, const std::string& text,
                             const std::string& marker);
  std::string NextIdLocked(const std::string& prefix);
  // A new free agent of `role`, with its event.
  nlohmann::json CreateAgentLocked(const std::string& role, const std::string& home_role,
                                   std::optional<int> slot);
  // Sets the number of agents of a role with fixed agents and keeps it as a
  // runtime override of the configured number.
  void SetRoleAgentsLocked(const std::string& role, int agents);
  int NextRuntimeSlotLocked();
  void ReconcileAgentsLocked();
  // True when the office has `office.agents` entries or runtime profiles
  // without a role, also removed ones.
  bool UsesUniversalAgentsLocked();
  nlohmann::json GoalLocked(const std::string& id);
  void AddTasksLocked(const std::string& goal_id, const nlohmann::json& tasks);
  std::optional<nlohmann::json> TaskLocked(const std::string& id);
  std::optional<nlohmann::json> AgentLocked(const std::string& id);
  static nlohmann::json Decode(nlohmann::json row);

  OfficeDatabase db_;
  std::mutex mutex_;
  std::condition_variable events_changed_;
};

}  // namespace naim::office
