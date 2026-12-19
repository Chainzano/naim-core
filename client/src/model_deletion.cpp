#include "naim/client/model_deletion.h"

#include <thread>
#include <utility>

#include "naim/client/client_refused_error.h"
#include "naim/client/client_transport_error.h"

namespace naim::client {

using nlohmann::json;

ModelDeletion::ModelDeletion(const Client& client, const std::string& model_id,
                             const std::chrono::milliseconds poll_interval)
    : client_(client), poll_interval_(poll_interval) {
  const auto response =
      client_.Call({.operation = "models.delete", .body = json{{"model_id", model_id}}});
  if (!response.Succeeded()) {
    throw ClientRefusedError(response);
  }
  const auto started = response.Json();
  if (started.contains("job")) {
    job_id_ = started.at("job").at("id");
    question_ = {.operation = "models.jobs"};
  } else if (started.contains("plan_id") && started.contains("run_id")) {
    question_ = {.operation = "models.deletion.status",
                 .body = json{{"plan_id", started.at("plan_id")},
                              {"run_id", started.at("run_id")}}};
  } else {
    throw ClientTransportError("The controller gave a wrong answer to the deletion.");
  }
}

ModelDeletionResult ModelDeletion::Wait() const {
  constexpr int kMostFailures = 10;
  for (int failures = 0; failures < kMostFailures;) {
    ClientResponse answer;
    try {
      answer = client_.Call(question_);
    } catch (const ClientTransportError&) {
      // The controller can restart. The status stays 0.
    }
    if (answer.Succeeded()) {
      failures = 0;
      auto deletion = Find(answer.Json());
      if (!deletion) {
        throw ClientTransportError("The controller does not know the deletion now.");
      }
      const auto state = deletion->value(job_id_.is_null() ? "state" : "status", "");
      if (state != "queued" && state != "running" && state != "issuing") {
        return {.completed = state == "completed", .deletion = std::move(*deletion)};
      }
    } else if (answer.status >= 400 && answer.status < 500) {
      throw ClientRefusedError(answer);
    } else {
      ++failures;
    }
    std::this_thread::sleep_for(poll_interval_);
  }
  throw ClientTransportError("The controller does not answer. The deletion can continue.");
}

std::optional<json> ModelDeletion::Find(const json& answer) const {
  if (job_id_.is_null()) {
    return std::optional<json>(std::in_place, answer);
  }
  for (const auto& job : answer.value("jobs", json::array())) {
    if (job.at("id") == job_id_) {
      return std::optional<json>(std::in_place, job);
    }
  }
  return std::nullopt;
}

}  // namespace naim::client
