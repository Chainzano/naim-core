#include "naim/control/training/training_ownership.h"

#include <cctype>
#include <utility>

#include "naim/control/auth/auth_support_service.h"
#include "naim/control/auth/mcp_keys.h"

using nlohmann::json;

namespace naim::controller {

TrainingOwnership::TrainingOwnership(ControllerStore& store, const TrainingCaller& caller)
    : store_(store), component_(!caller.component().empty()) {
  if (!caller.credentials()) {
    return;
  }
  const auto& credentials = *caller.credentials();
  const AuthSupportService auth;
  auto principal = auth.AuthenticateControllerUserSession(store, credentials);
  if (credentials.mcp_identity) {
    mcp_key_id_ = credentials.mcp_identity->key_id;
  } else if (!principal) {
    principal = auth.AuthenticateControllerServiceAccount(store, credentials, "training:write");
  }
  if (principal) {
    caller_ = std::move(principal->first);
  }
}

bool TrainingOwnership::CanChangeTraining() const {
  if (component_) {
    return true;
  }
  if (!caller_ || (caller_->role != "admin" && caller_->role != "training_operator" &&
                   caller_->role != "service")) {
    return false;
  }
  return mcp_key_id_.empty() ||
         McpKeys::Allows(McpKeys(store_.db_path()).Read(mcp_key_id_), "training", true);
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
  if (component_) {
    return true;
  }
  if (!caller_) {
    return false;
  }
  if (caller_->role == "admin") {
    return true;
  }
  if (caller_->role == "service") {
    return owner_user_id == 0;
  }
  return caller_->role == "training_operator" && owner_user_id > 0 &&
         owner_user_id == caller_->id;
}

bool TrainingOwnership::CanControlRun(const json& run) const {
  // An installation key can start a run for a named operator. It keeps the
  // control of that run.
  return OwnsUserRecord(RunOwner(run)) ||
         (caller_ && caller_->role == "service" && run.value("registered_by_user_id", -1) == 0);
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
    return CanControlRun(json::parse(run->payload_json));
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

std::optional<ServiceResult> TrainingOwnership::RefuseRun(const json& run) const {
  if (CanControlRun(run)) {
    return std::nullopt;
  }
  return RunRefusal();
}

std::optional<ServiceResult> TrainingOwnership::RefuseJob(const std::string& job_id) const {
  if (AllowsJob(job_id)) {
    return std::nullopt;
  }
  return JobRefusal();
}

std::optional<ServiceResult> TrainingOwnership::RefuseStageJobs(const json& body) const {
  if (AllowsStageJobs(body)) {
    return std::nullopt;
  }
  return RunRefusal();
}

std::optional<ServiceResult> TrainingOwnership::RefuseNewJob(const json& body) const {
  if (!body.is_object() || !body.contains("id") || !body.at("id").is_string()) {
    return std::nullopt;
  }
  const auto id = JobId(body.at("id"));
  if (!OwningRun(store_, id)) {
    return std::nullopt;
  }
  return RefuseJob(id);
}

ServiceResult TrainingOwnership::RunRefusal() {
  return {ServiceOutcome::Forbidden,
          {{"message",
            "Only the owner of this training run or an administrator can change it."}}};
}

ServiceResult TrainingOwnership::JobRefusal() {
  return {ServiceOutcome::Forbidden,
          {{"message",
            "Only the owner of this training job or an administrator can change it."}}};
}

}  // namespace naim::controller
