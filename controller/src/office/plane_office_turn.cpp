#include "office/plane_office_turn.h"

#include <algorithm>
#include <regex>
#include <utility>

#include <nlohmann/json.hpp>

#include "office/plane_office_service.h"

namespace naim::controller {

namespace {

using nlohmann::json;
using Clock = std::chrono::steady_clock;

json ParseBody(const HttpResponse& response) {
  auto body = json::parse(response.body, nullptr, false);
  return body.is_object() ? body : json::object();
}

bool Succeeded(const HttpResponse& response) {
  return response.status_code >= 200 && response.status_code < 300;
}

}  // namespace

OfficeTurnError::OfficeTurnError(int status,
                                 std::string code,
                                 const std::string& message,
                                 bool retryable)
    : std::runtime_error(message), status_(status), code_(std::move(code)), retryable_(retryable) {}

PlaneOfficeTurn::PlaneOfficeTurn(OfficeTransport& transport,
                                 const OfficeTurnRequest& request,
                                 std::chrono::milliseconds wait_limit)
    : transport_(transport) {
  const auto created =
      transport_.Send("POST", "/tasks", {},
                      json{{"role", request.role},
                           {"title", request.title.empty() ? request.role : request.title},
                           {"origin", request.origin.empty() ? "managed" : request.origin}}
                          .dump());
  const auto body = ParseBody(created);
  const auto code = PlaneOfficeService::ErrorCode(created);
  if (created.status_code == 404 && (code == "office_disabled" || code == "plane_not_found")) {
    return;  // The plane has no office: the call runs without a turn.
  }
  if (created.status_code == 400 && code == "invalid_request") {
    throw OfficeTurnError(409, "office_role_unknown",
                          "the office of the plane has no approved role '" + request.role + "'",
                          false);
  }
  if (!Succeeded(created) || !body.contains("id") || !body.at("id").is_string()) {
    throw OfficeTurnError(503, "office_unavailable",
                          "the office did not accept the turn (" +
                              (code.empty() ? std::to_string(created.status_code) : code) + ")",
                          true);
  }
  task_id_ = body.at("id").get<std::string>();
  try {
    WaitForLease(wait_limit);
  } catch (...) {
    Cancel();
    throw;
  }
  renewal_ = std::thread([this] { RenewLoop(); });
}

PlaneOfficeTurn::~PlaneOfficeTurn() {
  StopRenewal();
  if (active() && !ended_) {
    Cancel();
  }
}

void PlaneOfficeTurn::WaitForLease(std::chrono::milliseconds wait_limit) {
  const auto deadline = Clock::now() + wait_limit;
  for (;;) {
    const auto left =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
    if (left <= 0) {
      throw OfficeTurnError(503, "office_turn_timeout",
                            "no office agent took the turn in time", true);
    }
    const auto started = Clock::now();
    const auto response = transport_.Send(
        "GET", "/tasks/" + task_id_,
        {{"wait_ms", std::to_string(std::min<long long>(left, kWaitSliceMs))}}, "");
    const auto body = ParseBody(response);
    if (!Succeeded(response)) {
      throw OfficeTurnError(503, "office_unavailable",
                            "the office lost the turn (" +
                                PlaneOfficeService::ErrorCode(response) + ")",
                            true);
    }
    const auto state = body.value("state", std::string());
    if (state == "leased" && body.contains("lease_id") && body.at("lease_id").is_string()) {
      lease_id_ = body.at("lease_id").get<std::string>();
      return;
    }
    if (state != "ready") {
      throw OfficeTurnError(503, "office_turn_ended",
                            "the office ended the turn (" + state + ")", true);
    }
    // Through the hostd proxy the office does not hold the request.
    if (Clock::now() - started < kPollInterval) {
      std::this_thread::sleep_for(kPollInterval);
    }
  }
}

void PlaneOfficeTurn::RenewLoop() {
  std::unique_lock lock(mutex_);
  while (!stop_changed_.wait_for(lock, kRenewInterval, [this] { return stop_; })) {
    lock.unlock();
    try {
      const auto response = transport_.Send("POST", "/tasks/" + task_id_ + "/renew", {},
                                            json{{"lease_id", lease_id_}}.dump());
      if (response.status_code == 409) {
        return;  // The office ended the lease; the call goes on.
      }
    } catch (const std::exception&) {
      // The next renewal tries again before the lease ends.
    }
    lock.lock();
  }
}

void PlaneOfficeTurn::StopRenewal() {
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  stop_changed_.notify_all();
  if (renewal_.joinable()) {
    renewal_.join();
  }
}

void PlaneOfficeTurn::Finish(bool ok, const std::string& reason) {
  StopRenewal();
  if (!active() || ended_) {
    return;
  }
  ended_ = true;
  try {
    transport_.Send("POST", "/tasks/" + task_id_ + "/finish", {},
                    json{{"lease_id", lease_id_}, {"ok", ok}, {"reason", CleanText(reason, 200)}}
                        .dump());
  } catch (const std::exception&) {
    // The office fails the lease when it ends.
  }
}

void PlaneOfficeTurn::Cancel() {
  ended_ = true;
  try {
    transport_.Send("POST", "/tasks/" + task_id_ + "/cancel", {}, "{}");
  } catch (const std::exception&) {
    // The office cancels a turn that nobody waits for.
  }
}

std::string PlaneOfficeTurn::NormalizeRole(const std::string& value) {
  static const std::regex kRole(R"(^[a-z0-9][a-z0-9_-]{0,47}$)");
  return std::regex_match(value, kRole) ? value : std::string();
}

bool PlaneOfficeTurn::ServiceCaller(const std::string& owner_kind) {
  return owner_kind.starts_with("service_account:") ||
         owner_kind.starts_with("external_subject:");
}

std::string PlaneOfficeTurn::CleanText(const std::string& value, std::size_t max_size) {
  std::string result;
  for (const char ch : value) {
    if (result.size() >= max_size) {
      break;
    }
    if (ch >= 0x20 && ch < 0x7f) {
      result.push_back(ch);
    }
  }
  return result;
}

}  // namespace naim::controller
