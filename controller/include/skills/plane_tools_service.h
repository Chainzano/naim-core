#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "http/controller_http_transport.h"
#include "interaction/interaction_types.h"

namespace naim::controller {

// Plane tools: the hidden tools skill_read and skill_run that the controller
// adds to a model request when the plane has available program skills. The
// controller runs them itself between model calls. Context operations that
// only the client can do go to the client as the tool call naim_ctx.

inline constexpr int kMaxPlaneToolRounds = 8;
inline constexpr const char* kPlaneToolsSystemInstructionPayloadKey =
    "_naim_plane_tools_system_instruction";
inline constexpr const char* kSkillReadTool = "skill_read";
inline constexpr const char* kSkillRunTool = "skill_run";
inline constexpr const char* kNaimCtxTool = "naim_ctx";

// The plane owns these tool names. A client tool with one of them is rejected.
bool IsReservedPlaneToolName(std::string_view name);

// The client capabilities of the request field naim_ctx.capabilities.
bool IsNaimCtxCapability(std::string_view capability);

// Cuts text to at most max_bytes without splitting a UTF-8 character.
std::string TruncateUtf8(std::string text, std::size_t max_bytes);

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

struct PlaneToolsBackends {
  // Runs the program once in the plane skill runner (POST /v1/run). Throws
  // when the runner is not available.
  std::function<PlaneToolsRunnerReply(const std::string& db_path,
                                      const std::string& plane_name,
                                      const nlohmann::json& request,
                                      int timeout_ms)>
      run;
  // Does one operation of the groups knowledge and http. Throws PlaneCtxError
  // for a task error.
  std::function<PlaneCtxReply(const PlaneToolsScope& scope,
                              const std::string& op,
                              const nlohmann::json& args,
                              int timeout_ms)>
      ctx;
  // Revokes a version that broke its contract. Null: no revocation.
  std::function<void(const std::string& db_path,
                     const std::string& skill_id,
                     int version,
                     const std::string& reason)>
      revoke;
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
// Knowledge Vault and WebGateway. The caller sets `revoke`. A null
// `knowledge` sends through the KnowledgeVaultService of the controller.
PlaneToolsBackends DefaultPlaneToolsBackends(
    PlaneKnowledgeTransport knowledge = nullptr);

// Purges all skill data blocks of a plane from its Knowledge Vault (block id
// prefix). The controller calls it when it deletes the plane; a failure is
// logged.
void PurgePlaneSkillData(const std::string& db_path, const std::string& plane_name,
                         PlaneKnowledgeTransport knowledge = nullptr);

// The plane tools of one request. Prepare builds it before the request runs;
// it does not change after that.
class PlaneTools final {
 public:
  struct Skill {
    std::string id;
    std::string name;
    int current_version = 0;
    // The first text line of the usage of the current version.
    std::string summary;
    std::vector<std::string> allowed_effects;
  };
  // A suspended call that the client answered in this request.
  struct Resume {
    std::string call_id;
    int seq = 0;
    nlohmann::json client_content;
  };

  // Returns nullptr when the request needs no plane tools: the plane has no
  // available program skill and the history has no naim_ctx call. Sets
  // `error` and returns nullptr for an invalid naim_ctx answer. A running call
  // older than its time limit and 30 seconds is marked failed.
  static std::shared_ptr<const PlaneTools> Prepare(
      const PlaneInteractionResolution& resolution,
      const InteractionRequestContext& context, PlaneToolsBackends backends,
      std::optional<InteractionValidationError>* error);

  const PlaneToolsScope& scope() const { return scope_; }
  const PlaneToolsBackends& backends() const { return backends_; }
  const std::vector<Skill>& skills() const { return skills_; }
  const std::vector<std::string>& capabilities() const { return capabilities_; }
  const std::vector<Resume>& resumes() const { return resumes_; }
  const std::set<std::string>& referenced_calls() const {
    return referenced_calls_;
  }
  // The history has a naim_ctx call that the model must not see.
  bool has_naim_ctx() const { return has_naim_ctx_; }
  const Skill* FindSkill(const std::string& skill_id) const;
  bool HasCapability(const std::string& capability) const;
  // The call belongs to this plane and to the owner of this request. A call
  // of a continued session needs the same session.
  bool OwnsCall(const naim::SkillCallRecord& call) const;
  // The scope of a stored call for its context backends.
  PlaneToolsScope CallScope(const naim::SkillCallRecord& call) const;

  // The skill index for the system prompt. Empty when no skill is available.
  std::string SystemInstruction() const;
  // The tool definitions of skill_read and skill_run.
  nlohmann::json Definitions() const;

 private:
  PlaneToolsScope scope_;
  PlaneToolsBackends backends_;
  std::vector<Skill> skills_;
  std::vector<std::string> capabilities_;
  std::vector<Resume> resumes_;
  std::set<std::string> referenced_calls_;
  bool has_naim_ctx_ = false;
};

// A plane tools progress event: {"phase":"skill_run","skillId","version",
// "stage","percent"}.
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
    // call in place of each suspended skill_run call.
    nlohmann::json client_view = nlohmann::json::object();
    // The calls that the client answers: client tools and naim_ctx calls.
    nlohmann::json client_message = nlohmann::json::object();
  };

  PlaneToolsLoop(std::shared_ptr<const PlaneTools> tools,
                 PlaneToolsProgressFn progress);

  // Resumes the suspended calls that the client answered and rewrites the
  // history in payload["messages"] for the model: each naim_ctx call becomes
  // its skill_run call with the final result. Returns the client message when
  // a call needs the client again; the model is not called then. Throws
  // InteractionUpstreamHttpError 409 skill_call_running when another request
  // runs a call.
  std::optional<nlohmann::json> Begin(nlohmann::json* payload);

  // Removes the plane tools from `tools` and, while plane rounds are left,
  // inserts them at `position` (the end by default).
  void ApplyTools(nlohmann::json* tools,
                  std::size_t position = static_cast<std::size_t>(-1)) const;

  // Runs the plane calls of a model message.
  Round Execute(const nlohmann::json& assistant_message);

  int rounds() const { return rounds_; }

 private:
  struct Drive {
    nlohmann::json content;
    std::optional<nlohmann::json> naim_ctx_call;
  };

  nlohmann::json ReadSkill(const nlohmann::json& arguments) const;
  Drive RunSkill(const std::string& tool_call_id,
                 const nlohmann::json& arguments);
  // Runs a call until it completes, fails or needs the client. `admitted`
  // skips the version checks that a new call has just done.
  Drive DriveCall(naim::SkillCallRecord call, nlohmann::json journal,
                  const nlohmann::json& arguments, bool admitted);
  nlohmann::json RewriteHistory(const nlohmann::json& messages) const;

  std::shared_ptr<const PlaneTools> tools_;
  PlaneToolsProgressFn progress_;
  int rounds_ = 0;
};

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
