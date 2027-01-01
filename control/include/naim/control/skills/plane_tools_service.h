#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/interaction/interaction_types.h"
#include "naim/control/settings/control_settings.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// Plane tools: the hidden tools skill_read and skill_run that the controller
// adds to a model request when the plane has available program skills, and
// the tools of skill creation when the plane lets the model create skills.
// The controller runs them itself between model calls. Context operations
// that only the client can do go to the client as the tool call naim_ctx.
// A program whose data is on the device runs in the client executor: the
// controller replaces its skill_run call with the tool call naim_skill_exec.

inline constexpr int kMaxPlaneToolRounds = 8;
// A background skill creation job has more plane rounds than a response.
inline constexpr int kMaxBackgroundPlaneToolRounds = 24;
// A managed-inference request has a few plane rounds: its turn has a fixed
// time budget.
inline constexpr int kMaxManagedPlaneToolRounds = 3;
// Drafts of one skill in one creation (one request or one background job).
inline constexpr int kMaxAuthoringAttempts = 5;
// All drafts of one response, so that one response cannot load the skill
// runner without a bound.
inline constexpr int kMaxAuthoringDraftsPerResponse = 10;
inline constexpr const char* kPlaneToolsSystemInstructionPayloadKey =
    "_naim_plane_tools_system_instruction";
inline constexpr const char* kSkillReadTool = "skill_read";
inline constexpr const char* kSkillRunTool = "skill_run";
inline constexpr const char* kSkillDraftTool = "skill_draft";
inline constexpr const char* kSkillRevokeTool = "skill_revoke";
inline constexpr const char* kSkillCreateBackgroundTool = "skill_create_background";
inline constexpr const char* kNaimCtxTool = "naim_ctx";
inline constexpr const char* kNaimSkillExecTool = "naim_skill_exec";

// The plane owns these tool names. A client tool with one of them is rejected.
bool IsReservedPlaneToolName(std::string_view name);

// The function name of a tool call or tool definition, or "".
std::string PlaneToolCallName(const nlohmann::json& call);

// Cuts text to at most max_bytes without splitting a UTF-8 character.
std::string TruncateUtf8(std::string text, std::size_t max_bytes);

// The result of a plane tool call that failed: {"error": code, "message"}.
nlohmann::json PlaneToolErrorContent(const std::string& code, const std::string& message);
// Parses JSON text; returns `fallback` for invalid text.
nlohmann::json ParsePlaneToolJson(const std::string& text, nlohmann::json fallback);

// The request owner and the Knowledge Vault scope of a skill call. A new call
// takes it from its request; a resumed call keeps the stored one.
struct PlaneToolsScope {
  std::string db_path;
  naim::DesiredState desired_state;
  std::string owner_kind;
  std::optional<int> owner_user_id;
  // The continued conversation session, empty without one.
  std::string session_id;
  std::string knowledge_scope_id;
  std::vector<std::string> selected_knowledge_ids;
  // The context operations of a call also get the called version, the root
  // skill of its chain (the namespace of its data) and the effects that the
  // version declares and the plane binding allows.
  std::string skill_id;
  int skill_version = 0;
  std::string root_skill_id;
  std::vector<std::string> effects;
  // The skill call and its operation "<call id>:<seq>": a put that the vault
  // already did for this operation is not done again.
  std::string call_id;
  std::string operation_id;
  // The protected Knowledge Vault scope of the owner (KnowledgeOwnerIdentity).
  // The knowledge backends set it when it is empty.
  std::string owner_scope;
  // The plane that runs the model of this request. A violation and
  // skill_revoke block a version only for this model.
  std::string model_plane;
  // The package of the called version: a public read sends the device grant
  // of this package.
  std::string package_sha256;
};

// The result of one controller context operation and its receipt.
struct PlaneCtxReply {
  nlohmann::json value;
  nlohmann::json receipt;
};

// A context operation failed, for example a block was not found. This is a
// task error: the program gets it as the operation result.
class PlaneCtxError final : public std::runtime_error {
 public:
  PlaneCtxError(const std::string& message, nlohmann::json receipt);
  const nlohmann::json& receipt() const noexcept;

 private:
  nlohmann::json receipt_;
};

struct PlaneToolsRunnerReply {
  int status_code = 0;
  nlohmann::json body;
};

// The answer of a SkillsFactory request.
struct PlaneToolsFactoryReply {
  int status_code = 0;
  nlohmann::json body;
};

struct PlaneToolsBackends {
  // Runs the program once in the plane skill runner (POST /v1/run). Throws
  // when the runner is not available.
  std::function<PlaneToolsRunnerReply(const std::string& db_path,
                                      const std::string& plane_name,
                                      const nlohmann::json& request,
                                      int timeout_ms)>
      run;
  // Does one operation of the groups knowledge, http and service. Throws PlaneCtxError
  // for a task error.
  std::function<PlaneCtxReply(const PlaneToolsScope& scope,
                              const std::string& op,
                              const nlohmann::json& args,
                              int timeout_ms)>
      ctx;
  // Sends one request to SkillsFactory, through its upstream when the
  // controller has one: the method, the path under /api/v1/skills-factory
  // and the JSON body (null: no body). Null: the model cannot create skills.
  std::function<PlaneToolsFactoryReply(const std::string& db_path,
                                       const std::string& method,
                                       const std::string& path,
                                       const nlohmann::json& body)>
      factory;
  // Attaches a skill that the model created to the plane at its first
  // approval; a new binding gets `effects` (PlaneSkillCatalogService).
  std::function<void(const std::string& db_path,
                     const std::string& plane_name,
                     const std::string& skill_id,
                     const std::vector<std::string>& effects)>
      attach;
};

// One request to the plane Knowledge Vault service: the method, the service
// path (for example /v1/search) and the JSON body (null: no body).
using PlaneKnowledgeTransport = std::function<HttpResponse(
    const PlaneToolsScope& scope, const std::string& method,
    const std::string& path, const nlohmann::json& body, int timeout_ms)>;

// The most keys that one namespace (plane, owner, root skill) of program
// skill data keeps.
inline constexpr int kMaxSkillDataKeys = 1000;

// The backends of a controller process: the plane skill runner and the plane
// Knowledge Vault and WebGateway. A null `knowledge` sends through the
// KnowledgeVaultService of the controller.
PlaneToolsBackends DefaultPlaneToolsBackends(
    const ControlSettings& settings, PlaneKnowledgeTransport knowledge = nullptr);

// Purges all skill data blocks of a plane from its Knowledge Vault (block id
// prefix). The controller calls it when it deletes the plane; a failure is
// logged.
void PurgePlaneSkillData(const ControlSettings& settings, const std::string& db_path,
                         const std::string& plane_name,
                         PlaneKnowledgeTransport knowledge = nullptr);

class SkillAuthoring;

// The plane tools of one request. Prepare builds it before the request runs;
// it does not change after that. Only the skill creation state changes.
class PlaneTools final {
 public:
  struct Skill {
    std::string id;
    std::string name;
    // The version that this model runs: the current version of the skill, or
    // the newest other approved version when this model blocks the current one.
    int current_version = 0;
    // The first text line of the usage of this version.
    std::string summary;
    std::vector<std::string> allowed_effects;
    // "program" or "instructions". The model reads an instructions skill
    // with skill_read and follows its usage; only a program skill runs.
    std::string kind = "program";
  };
  // A suspended call that the client answered in this request: a naim_ctx
  // operation of a plane call, or the naim_skill_exec result of a device call.
  struct Resume {
    std::string call_id;
    int seq = 0;
    nlohmann::json client_content;
    bool device = false;
  };

  // Returns nullptr when the request needs no plane tools: the plane has no
  // available skill and the history has no naim_ctx call. Sets
  // `error` and returns nullptr for an invalid naim_ctx answer. A running call
  // older than its time limit and 30 seconds is marked failed.
  // When the plane lets the model create skills, the tools get `authoring`
  // (a background job gives its own), else a new creation of this request.
  static std::shared_ptr<const PlaneTools> Prepare(
      const PlaneInteractionResolution& resolution,
      const InteractionRequestContext& context, PlaneToolsBackends backends,
      std::optional<InteractionValidationError>* error,
      std::shared_ptr<SkillAuthoring> authoring = nullptr);

  const PlaneToolsScope& scope() const { return scope_; }
  const PlaneToolsBackends& backends() const { return backends_; }
  const std::vector<Skill>& skills() const { return skills_; }
  // The skill creation of this request or job; null when the plane does not
  // let the model create skills.
  SkillAuthoring* authoring() const { return authoring_.get(); }
  // The tools are the tools of a background skill creation job.
  bool background() const;
  int max_rounds() const;
  // True for a managed-inference request: only pinned program skills.
  bool managed() const;
  // A response that creates skills only in background jobs: a managed
  // turn, or a plane whose answer budget is smaller than one job call.
  bool background_only() const { return background_only_; }
  // The served model name and the session key of background jobs: the
  // stored conversation session, empty without one.
  const std::string& model() const { return model_; }
  const std::string& job_session_id() const { return job_session_id_; }
  const std::vector<std::string>& capabilities() const { return capabilities_; }
  const std::optional<NaimCtxExecutor>& executor() const { return executor_; }
  const std::vector<Resume>& resumes() const { return resumes_; }
  const std::set<std::string>& referenced_calls() const {
    return referenced_calls_;
  }
  // The history has a naim_ctx or naim_skill_exec call that the model must
  // not see.
  bool has_naim_ctx() const { return has_naim_ctx_; }
  const Skill* FindSkill(const std::string& skill_id) const;
  bool HasCapability(const std::string& capability) const;
  // The call belongs to this plane and to the owner of this request. A call
  // of a continued session needs the same session.
  bool OwnsCall(const naim::SkillCallRecord& call) const;
  // The scope of a stored call for its context backends.
  PlaneToolsScope CallScope(const naim::SkillCallRecord& call) const;

  // The skill index and the rules of skill creation for the system prompt.
  // Empty when no skill is available and the model cannot create skills.
  std::string SystemInstruction(bool compact_catalog = false) const;
  // The tool definitions for the next model call: skill_read for the
  // available skills, skill_run for the program skills, and the tools of
  // skill creation.
  nlohmann::json Definitions() const;

 private:
  PlaneToolsScope scope_;
  PlaneToolsBackends backends_;
  std::vector<Skill> skills_;
  std::shared_ptr<SkillAuthoring> authoring_;
  std::string model_;
  std::string job_session_id_;
  std::vector<std::string> capabilities_;
  std::optional<NaimCtxExecutor> executor_;
  std::vector<Resume> resumes_;
  std::set<std::string> referenced_calls_;
  bool has_naim_ctx_ = false;
  bool managed_ = false;
  bool background_only_ = false;
};

// The conversation of the background skill jobs of a request: its saved
// session, or "key:<conversation_key>" of a request that keeps no history.
// Empty: the request has no conversation and gets no job notices.
std::string SkillJobConversation(const InteractionRequestContext& context);

// The skill creation of one request (plane tool rounds of a response) or of
// one background job. The calls of one creation run in one thread, one after
// another, so it needs no lock.
class SkillAuthoring final {
 public:
  using Clock = std::chrono::steady_clock;

  // "reply" or "background".
  std::string created_in = "reply";
  // The job and its session; empty in a response.
  std::string job_id;
  std::string session_id;
  // The skill id that the job announced; each draft of the job uses it.
  std::string job_skill_id;
  // A job ends at this time, when `stopping` is set (the controller stops)
  // or when `still_running` returns false (the job was cancelled). The job
  // checks `still_running` at most once per second.
  std::optional<Clock::time_point> deadline;
  const std::atomic<bool>* stopping = nullptr;
  std::function<bool()> still_running;

  // The drafts of each skill in this creation.
  std::map<std::string, int> attempts;
  // The skill of each new skill name in this creation, so that a draft
  // without skillId that repeats a name changes the same skill.
  std::map<std::string, std::string> skill_by_name;
  // The skills that this creation approved. skill_run can call them in the
  // same response.
  std::vector<PlaneTools::Skill> created;
  // The result of the last skill_draft call, or null.
  nlohmann::json last_result;
  // The last fault that was not a failed draft, for example a skill runner
  // that did not answer.
  std::string last_error;
  // How the model work of a background job ended: {"text", "stopReason",
  // "finishReason", "completionTokens"}, or null.
  nlohmann::json model_end = nullptr;
  // skill_draft calls (the bound of a creation) and the drafts that became
  // a SkillsFactory version (the attempts of a job).
  int drafts = 0;
  int versions = 0;
  bool approved = false;

  // The creation must stop. A response never stops.
  bool Stopped();
  bool TimedOut() const { return deadline && Clock::now() >= *deadline; }

 private:
  bool cancelled_ = false;
  Clock::time_point checked_{};
};

// A plane tools progress event: {"phase":"skill_run","skillId","version",
// "stage","percent"}, or {"phase":"skill_authoring","skillId","version",
// "stage","attempt"}.
using PlaneToolsProgressFn = std::function<void(const nlohmann::json& event)>;

// The plane tool rounds of one request execution.
class PlaneToolsLoop final {
 public:
  enum class Step {
    // The message has no plane tool call.
    kNone,
    // All calls were plane calls: add `assistant` and `results` to the
    // running payload and call the model again.
    kContinue,
    // The client must answer `client_message`.
    kClient,
    // The model called plane tools after the round limit again: stop.
    kLimit,
  };
  struct Round {
    Step step = Step::kNone;
    // The model message without private fields.
    nlohmann::json assistant = nlohmann::json::object();
    // One role tool message per finished plane call.
    nlohmann::json results = nlohmann::json::array();
    // The model message as the client sees it: every call, and a naim_ctx
    // or naim_skill_exec call in place of each suspended skill_run call.
    nlohmann::json client_view = nlohmann::json::object();
    // The calls that the client answers: client tools, naim_ctx and
    // naim_skill_exec calls.
    nlohmann::json client_message = nlohmann::json::object();
  };

  PlaneToolsLoop(std::shared_ptr<const PlaneTools> tools,
                 PlaneToolsProgressFn progress);

  // Resumes the suspended calls that the client answered and rewrites the
  // history in payload["messages"] for the model: each naim_ctx and
  // naim_skill_exec call becomes its skill_run call with the final result.
  // Returns the client message when a call needs the client again; the model
  // is not called then. Throws
  // InteractionUpstreamHttpError 409 skill_call_running when another request
  // runs a call.
  std::optional<nlohmann::json> Begin(nlohmann::json* payload);

  // Removes the plane tools from `tools` and, while plane rounds are left,
  // inserts them at `position` (the end by default).
  void ApplyTools(nlohmann::json* tools,
                  std::size_t position = static_cast<std::size_t>(-1)) const;
  void ApplyTools(nlohmann::json* tools, std::size_t position,
                  bool compact_skill_ids) const;

  // Runs the plane calls of a model message.
  Round Execute(const nlohmann::json& assistant_message);

  int rounds() const { return rounds_; }

 private:
  struct Drive {
    nlohmann::json content;
    // A naim_ctx or naim_skill_exec call that the client answers.
    std::optional<nlohmann::json> client_call;
  };

  nlohmann::json ReadSkill(const nlohmann::json& arguments) const;
  // The tools of skill creation; they are in skill_authoring_service.cpp.
  nlohmann::json DraftSkill(const nlohmann::json& arguments);
  nlohmann::json RevokeSkill(const nlohmann::json& arguments) const;
  nlohmann::json CreateInBackground(const nlohmann::json& arguments) const;
  Drive RunSkill(const std::string& tool_call_id,
                 const nlohmann::json& arguments);
  // Runs a call until it completes, fails or needs the client. `admitted`
  // skips the version checks that a new call has just done.
  Drive DriveCall(naim::SkillCallRecord call, nlohmann::json journal,
                  const nlohmann::json& arguments, bool admitted);
  // Checks the naim_skill_exec result of a claimed device call and finishes
  // the call. An `unavailable` client runs the call once in the plane.
  Drive FinishDeviceCall(naim::SkillCallRecord call, const nlohmann::json& client_content);
  nlohmann::json RewriteHistory(const nlohmann::json& messages) const;

  std::shared_ptr<const PlaneTools> tools_;
  PlaneToolsProgressFn progress_;
  int rounds_ = 0;
  // The skill reads of this request, so that a second read of the same skill
  // does not use a plane round for the same text again.
  std::set<std::string> read_skills_;
};

// The answer of a skill call route: the HTTP status and a JSON body, or the
// raw JSON text of a package blob.
struct PlaneSkillCallReply {
  int status_code = 200;
  nlohmann::json body = nlohmann::json::object();
  std::optional<std::string> raw;
};

// The error answer of a skill call route: {"error": code, "message"}.
PlaneSkillCallReply SkillCallRouteError(int status, const std::string& code,
                                        const std::string& message);

// GET .../interaction/skill-calls/<id>/packages/<sha256>: the package blob of
// a version in the chain of an open device call of the caller; else 404.
PlaneSkillCallReply LoadSkillCallPackage(const PlaneTools& tools, const std::string& call_id,
                                         const std::string& sha256);

// POST .../interaction/skill-calls/<id>/ctx {"seq","op","args"}: one
// knowledge or http operation of an open device call of the caller, done by
// the controller backends. A stored seq answers its stored entry again.
PlaneSkillCallReply ServeSkillCallCtx(const PlaneTools& tools, const std::string& call_id,
                                      const nlohmann::json& body);

// Hides the stream deltas of plane tool calls from the client. The visible
// calls get indexes 0, 1, 2... in the order they are shown.
class PlaneToolDeltaFilter final {
 public:
  // Returns the tool-call deltas that the client may see.
  nlohmann::json Filter(const nlohmann::json& deltas);
  // Returns the held deltas of calls that are not plane calls. Call it at the
  // end of the stream.
  nlohmann::json Flush();

 private:
  enum class State { kUnknown, kHidden, kShown };
  void Show(int index, nlohmann::json* visible);
  std::map<int, std::string> names_;
  std::map<int, State> states_;
  std::map<int, nlohmann::json> held_;
  std::map<int, int> visible_indexes_;
};

}  // namespace naim::controller
