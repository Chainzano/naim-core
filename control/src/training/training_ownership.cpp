#include "naim/control/training/training_ownership.h"

#include <cctype>
#include <string_view>
#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/training/training_request_credentials.h"

using nlohmann::json;

namespace naim::controller {

namespace {

constexpr std::string_view kRoot = "/api/v1/training/";

}  // namespace

TrainingOwnership::TrainingOwnership(ControllerStore& store,
                                     const HttpRequest& request)
    : store_(store), request_(request) {
  const AuthSupportService auth;
  const auto credentials = TrainingRequestCredentials::From(request);
  auto principal = auth.AuthenticateControllerUserSession(store, credentials);
  if (!principal && !request.mcp_identity) {
    principal =
        auth.AuthenticateControllerServiceAccount(store, credentials, "training:write");
  }
  if (principal) {
    caller_ = std::move(principal->first);
  }
}

bool TrainingOwnership::Authenticated() const { return caller_.has_value(); }

bool TrainingOwnership::CanChangeTraining() const {
  if (!caller_ || (caller_->role != "admin" && caller_->role != "training_operator" &&
                   caller_->role != "service")) {
    return false;
  }
  return !request_.mcp_identity ||
         McpKeys::Allows(McpKeys(store_.db_path()).Read(request_.mcp_identity->key_id),
                         "training", true);
}

int TrainingOwnership::CallerUserId() const { return caller_ ? caller_->id : 0; }

int TrainingOwnership::RunOwner(const json& run) {
  const auto user = run.value("operator", json::object()).value("user_id", 0);
  return user > 0 ? user : run.value("registered_by_user_id", 0);
}

std::optional<ModelTrainingRunRecord> TrainingOwnership::OwningRun(
    ControllerStore& store, const std::string& job_id, std::string* block_id) {
  for (const auto& run : store.LoadModelTrainingRuns()) {
    const auto payload = json::parse(run.payload_json);
    for (const auto& stage : payload.at("stages")) {
      if (stage.value("reused", false)) {
        continue;
      }
      for (const auto& id : stage.at("job_ids")) {
        if (id == job_id) {
          if (block_id) {
            *block_id = stage.at("key").get<std::string>();
          }
          return run;
        }
      }
    }
  }
  return std::nullopt;
}

bool TrainingOwnership::OwnsUserRecord(int owner_user_id) const {
  if (caller_->role == "admin") {
    return true;
  }
  if (caller_->role == "service") {
    return owner_user_id == 0;
  }
  return caller_->role == "training_operator" && owner_user_id > 0 &&
         owner_user_id == caller_->id;
}

bool TrainingOwnership::AllowsRun(const json& run) const {
  // An installation key can start a run for a named operator. It keeps the
  // control of that run.
  return OwnsUserRecord(RunOwner(run)) ||
         (caller_->role == "service" && run.value("registered_by_user_id", -1) == 0);
}

bool TrainingOwnership::CanControlRun(const json& run) const {
  return Authenticated() && AllowsRun(run);
}

std::string TrainingOwnership::JobId(const json& value) {
  const auto& text = value.get_ref<const std::string&>();
  const auto space = [&](std::size_t index) {
    return std::isspace(static_cast<unsigned char>(text[index])) != 0;
  };
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && space(begin)) {
    ++begin;
  }
  while (end > begin && space(end - 1)) {
    --end;
  }
  return text.substr(begin, end - begin);
}

bool TrainingOwnership::AllowsJob(const std::string& job_id) const {
  if (const auto run = OwningRun(store_, job_id)) {
    return AllowsRun(json::parse(run->payload_json));
  }
  return !store_.LoadModelTrainingJob(job_id) ||
         OwnsUserRecord(store_.LoadModelTrainingJobOwner(job_id));
}

// A run controls the jobs of its stages. A caller must not get the control of a
// job through a run. A reused stage only reads the result of its job.
bool TrainingOwnership::AllowsStageJobs(const json& body) const {
  if (!body.is_object()) {
    return true;
  }
  if (const auto job = body.find("job_id");
      job != body.end() && job->is_string() && !AllowsJob(JobId(*job))) {
    return false;
  }
  const auto stages = body.find("stages");
  if (stages == body.end() || !stages->is_array()) {
    return true;
  }
  for (const auto& stage : *stages) {
    if (!stage.is_object() || !stage.contains("job_ids") ||
        !stage.at("job_ids").is_array() ||
        (stage.contains("reused") && stage.at("reused") == true)) {
      continue;
    }
    for (const auto& job : stage.at("job_ids")) {
      if (job.is_string() && !AllowsJob(JobId(job))) {
        return false;
      }
    }
  }
  return true;
}

bool TrainingOwnership::AllowsTarget(const std::string& target) const {
  const auto slash = target.find('/');
  const auto kind = target.substr(0, slash);
  const auto body = json::parse(request_.body, nullptr, false);
  if (slash == std::string::npos) {
    if (kind == "jobs") {
      // A new job can belong to a planned stage of a run.
      return !body.is_object() || !body.contains("id") || !body.at("id").is_string() ||
             !OwningRun(store_, JobId(body.at("id"))) || AllowsJob(JobId(body.at("id")));
    }
    return AllowsStageJobs(body);
  }
  const auto rest = target.substr(slash + 1);
  const auto id = rest.substr(0, rest.find('/'));
  if (kind == "jobs") {
    return AllowsJob(id);
  }
  const auto run = store_.LoadModelTrainingRun(id);
  return !run || (AllowsRun(json::parse(run->payload_json)) && AllowsStageJobs(body));
}

bool TrainingOwnership::Covers(const HttpRequest& request) {
  if (request.method == "GET" || request.method == "HEAD" ||
      !request.path.starts_with(kRoot)) {
    return false;
  }
  const auto target = request.path.substr(kRoot.size());
  if (target == "runs/compare") {
    return request.method != "POST";
  }
  return target == "jobs" || target.starts_with("jobs/") || target == "runs" ||
         target.starts_with("runs/");
}

std::optional<TrainingOwnership::Refusal> TrainingOwnership::RefuseChange() const {
  const auto target = request_.path.substr(kRoot.size());
  const bool job = target.starts_with("jobs");
  if (!Authenticated()) {
    return Refusal{401, "Sign in to change Training work."};
  }
  if (!AllowsTarget(target)) {
    return Refusal{403, job ? "Only the owner of this training job or an "
                              "administrator can change it."
                            : "Only the owner of this training run or an "
                              "administrator can change it."};
  }
  return std::nullopt;
}

}  // namespace naim::controller
