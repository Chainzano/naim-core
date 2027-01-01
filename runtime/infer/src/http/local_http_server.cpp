#include "cache_warmup.h"
#include "naim/runtime/draft_policy.h"
#include "naim/runtime/infer/http/local_http_server.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <string>
#include <syncstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

#include <nlohmann/json.hpp>

#include "naim/runtime/dispatch_reservation_contract.h"
#include "naim/runtime/infer/runtime/infer_runtime_support.h"
#include "naim/state/plane_runtime_token.h"

namespace naim::infer {
namespace {
struct RouteLease {
  ReplicaAffinityRouter& router;
  const std::string& upstream;
  std::uint64_t& ticket;
  bool released = false;
  void Finish(bool retain_context) {
    if (ticket != 0 && !released) {
      router.Release(upstream, ticket, retain_context);
      released = true;
    }
  }
  ~RouteLease() {
    try {
      Finish(false);
    } catch (const std::exception&) {
      // The request exit path must not terminate the gateway.
    }
  }
};

ReplicaAffinityRouter::SlotStates ReadSlots(
    ReplicaAffinityRouter& router, const std::vector<std::string>& eligible,
    const std::string& body, int parallel_slots) {
  using Json = nlohmann::ordered_json;
  const auto payload = Json::parse(body, nullptr, false);
  ReplicaAffinityRouter::SlotStates states;
  if (!payload.is_object() || payload.value("cache_prompt", Json(true)) != true) return states;
  Json query = Json::object();
  for (const auto* key : {"__naim_kv_scope", "__naim_kv_proof"}) {
    const auto field = payload.find(key);
    if (field == payload.end() || !field->is_string() ||
        field->get_ref<const std::string&>().size() != 64) return states;
    query[key] = *field;
  }
  const auto plan = router.PlanProbes(eligible, body, parallel_slots,
                                      ReplicaAffinityRouter::ConfiguredProbeMode());
  query["hashes"] = plan.hashes;
  const auto wire = query.dump();
  states.shortlist = plan.shortlist;
  states.adaptive = plan.adaptive;
  const auto& workers = plan.workers;
  std::vector<std::future<std::string>> replies;
  for (const auto& worker : workers)
    replies.push_back(std::async(std::launch::async, runtime_support::ProbeKvMatch,
                                 worker, std::cref(wire)));
  for (std::size_t i = 0; i < replies.size(); ++i) {
    const auto result = Json::parse(replies[i].get(), nullptr, false);
    if (!result.is_object() || !result.value("interactive", Json{}).is_boolean()) continue;
    const auto number = [&](const char* key) {
      auto value = result.find(key);
      return value != result.end() && value->is_number_unsigned()
                 ? value->get<std::size_t>() : std::size_t(-1);
    };
    ReplicaAffinityRouter::SlotState state{number("matched"), number("busy"),
                                           number("slots"), number("available"),
                                           result.value("interactive", Json(false)) == true,
                                           number("reserved")};
    if (state.slots && state.slots <= 65536 && state.busy <= state.slots &&
        state.reserved <= state.slots &&
        state.available <= state.slots - state.busy && state.matched <= plan.hashes.size())
      states.emplace(workers[i], state);
  }
  return states;
}
}  // namespace

std::optional<SimpleResponse> runtime_support::LocalHttpFailureResponse(
    std::exception_ptr error, bool response_started) {
  if (response_started || !error) {
    return std::nullopt;
  }
  try {
    std::rethrow_exception(error);
  } catch (const nlohmann::json::exception&) {
    return SimpleResponse{
        400, "application/json", R"({"status":"error","message":"invalid JSON request"})"};
  } catch (...) {
    return SimpleResponse{
        500, "application/json", R"({"status":"error","message":"internal inference error"})"};
  }
}

LocalHttpServer::LocalHttpServer(
    std::string host,
    int port,
    std::string service_name,
    const RuntimeConfig& config,
    LlamaLibraryEngine* engine,
    const InferSignalService& signal_service,
    bool dynamic_upstream,
    std::optional<UpstreamTarget> upstream,
    bool llama_server_worker)
    : host_(std::move(host)),
      port_(port),
      service_name_(std::move(service_name)),
      config_(config),
      engine_(engine),
      signal_service_(signal_service),
      dynamic_upstream_(dynamic_upstream),
      upstream_(std::move(upstream)),
      llama_server_worker_(llama_server_worker) {}

LocalHttpServer::~LocalHttpServer() {
  Stop();
}

void LocalHttpServer::Start() {
  listen_fd_ = runtime_support::CreateListenSocket(host_, port_);
  running_ = true;
  worker_ = std::thread([this]() { AcceptLoop(); });
}

void LocalHttpServer::Stop() {
  running_ = false;
  if (listen_fd_ >= 0) {
    shutdown(listen_fd_, SHUT_RDWR);
  }
  if (worker_.joinable()) {
    worker_.join();
  }
  {
    std::unique_lock lock(clients_mutex_);
    for (const int fd : clients_) shutdown(fd, SHUT_RDWR);
    clients_done_.wait(lock, [this] { return clients_.empty(); });
  }
  ReleaseExpiredDispatchPlans(true);
  if (listen_fd_ >= 0) {
    close(listen_fd_);
    listen_fd_ = -1;
  }
}

void LocalHttpServer::ReleaseExpiredDispatchPlans(bool all) {
  std::lock_guard lock(dispatch_plans_mutex_);
  const auto now = std::chrono::steady_clock::now();
  std::erase_if(dispatch_plans_, [&](const auto& pair) {
    const auto& plan = pair.second;
    if (!all && plan.expires > now) return false;
    affinity_router_.Release(plan.upstream, plan.ticket, false);
    return true;
  });
}

void LocalHttpServer::AcceptLoop() {
  while (running_ && !signal_service_.StopRequested()) {
    const int client_fd = accept(listen_fd_, nullptr, nullptr);
    if (client_fd < 0) {
      if (running_ && errno == EINTR) {
        continue;
      }
      break;
    }
    if (!connection_limiter_.TryAcquire()) {
      runtime_support::SendErrorResponse(client_fd, 503,
                                         "too many concurrent connections");
      shutdown(client_fd, SHUT_RDWR);
      close(client_fd);
      continue;
    }
    {
      const std::lock_guard lock(clients_mutex_);
      clients_.insert(client_fd);
    }
    const auto finish = [this, client_fd] {
      const std::lock_guard lock(clients_mutex_);
      shutdown(client_fd, SHUT_RDWR);
      close(client_fd);
      clients_.erase(client_fd);
      connection_limiter_.Release();
      if (clients_.empty()) clients_done_.notify_all();
    };
    try {
      std::thread([this, client_fd, finish] {
        HandleClient(client_fd);
        finish();
      }).detach();
    } catch (const std::system_error&) {
      finish();
    }
  }
  running_ = false;
}

void LocalHttpServer::HandleClient(int client_fd) noexcept {
  bool response_started = false;
  try {
    ServeClient(client_fd, response_started);
  } catch (...) {
    try {
      const auto response =
          runtime_support::LocalHttpFailureResponse(std::current_exception(), response_started);
      if (response) {
        runtime_support::SendResponse(client_fd, *response);
      }
    } catch (...) {
      // Close the connection if the worker cannot send an error response.
    }
  }
}

void LocalHttpServer::ServeClient(int client_fd, bool& response_started) {
  const auto read_result = naim::core::ReadBoundedHttpRequest(
      client_fd, naim::core::BoundedHttpReadLimits{},
      [](const std::string &request_data) {
        const std::size_t headers_end = request_data.find("\r\n\r\n");
        if (headers_end == std::string::npos) {
          return std::size_t{0};
        }
        const HttpRequest partial =
            runtime_support::ParseHttpRequest(request_data);
        const auto content_length = partial.headers.find("content-length");
        const std::size_t body_bytes =
            content_length == partial.headers.end()
                ? 0
                : static_cast<std::size_t>(std::stoull(content_length->second));
        return headers_end + 4 + body_bytes;
      });
  if (read_result.status == naim::core::BoundedHttpReadStatus::complete) {
    const std::string &request_data = read_result.request_data;
    const HttpRequest request = runtime_support::ParseHttpRequest(request_data);
    const auto reservation = request.headers.find(naim::kDispatchReservationHeader);
    const auto proof = request.headers.find(naim::kDispatchProofHeader);
    const auto excluded = request.headers.find(naim::kDispatchExcludedHeader);
    const bool prepare_dispatch = request.path == "/v1/chat/completions/dispatch/prepare";
    if (dynamic_upstream_) ReleaseExpiredDispatchPlans();
    std::optional<DispatchPlan> prepared;
    std::string dispatch_digest;
    std::set<std::string> excluded_replicas;
    const bool shadow_dispatch = prepare_dispatch && reservation != request.headers.end() &&
        std::string_view(reservation->second).starts_with(naim::kDispatchShadowPrefix);
    if (prepare_dispatch || reservation != request.headers.end() || proof != request.headers.end() ||
        excluded != request.headers.end()) {
      const auto reject = [&] {
        response_started = true;
        runtime_support::SendErrorResponse(client_fd, 403, "invalid dispatch reservation");
      };
      if (!dynamic_upstream_ || !config_.protected_plane || config_.dispatch_reservation_key.empty() ||
          request.method != "POST" || (!prepare_dispatch && request.path != "/v1/chat/completions") ||
          reservation == request.headers.end() || proof == request.headers.end() ||
          (excluded != request.headers.end() &&
           (!prepare_dispatch || excluded->second.size() > naim::kMaxDispatchExcludedBytes)) ||
          !naim::IsDispatchReservationHeader(reservation->second) ||
          !naim::IsDispatchReservation(proof->second)) {
        reject();
        return;
      }
      dispatch_digest = naim::ComputeSha256Hex(request.body);
      if (prepare_dispatch) {
        const auto signed_exclusions = excluded == request.headers.end()
            ? std::string_view{} : std::string_view(excluded->second);
        if (!naim::PlaneRuntimeTokenMatches(proof->second, naim::SignDispatchReservation(
                config_.dispatch_reservation_key, "prepare", reservation->second,
                signed_exclusions, dispatch_digest))) {
          reject();
          return;
        }
        if (excluded != request.headers.end()) {
          const auto list = nlohmann::json::parse(excluded->second, nullptr, false);
          if (!list.is_array() || std::any_of(list.begin(), list.end(), [](const auto& entry) {
                return !entry.is_string() || entry == "";
              })) {
            reject();
            return;
          }
          for (const auto& entry : list) excluded_replicas.insert(entry.get<std::string>());
        }
      } else {
        {
          std::lock_guard lock(dispatch_plans_mutex_);
          const auto plan = dispatch_plans_.find(reservation->second);
          if (plan != dispatch_plans_.end() && plan->second.expires > std::chrono::steady_clock::now() &&
              plan->second.digest == dispatch_digest &&
              naim::PlaneRuntimeTokenMatches(proof->second, naim::SignDispatchReservation(
                  config_.dispatch_reservation_key, "execute", reservation->second,
                  plan->second.replica + ":" + plan->second.nonce, dispatch_digest))) {
            prepared = std::move(plan->second);
            dispatch_plans_.erase(plan);
          }
        }
        if (!prepared) {
          reject();
          return;
        }
      }
    }
    if (dynamic_upstream_ && request.path == "/internal/kv-match") {
      response_started = true;
      runtime_support::SendErrorResponse(client_fd, 403, "worker route only");
      return;
    }
    if (dynamic_upstream_) {
      // Rank healthy replicas that support this request by expected
      // completion time. Other calls take the replicas in turn.
      std::string lease = prepared ? std::move(prepared->upstream) : std::string{};
      std::uint64_t ticket = prepared ? prepared->ticket : 0;
      RouteLease route_lease{affinity_router_, lease, ticket};
      ReplicaAffinityRouter::RouteEstimate estimate;
      std::size_t eligible = 0;
      ReplicaAffinityRouter::SlotStates live;
      std::int64_t probe_ms = 0;
      const bool isolated = config_.protected_plane && config_.runtime_engine == "llama.cpp";
      const auto slots = isolated && config_.enable_prefix_caching ? config_.max_num_seqs : 1;
      std::optional<UpstreamTarget> upstream;
      const bool auto_draft = config_.runtime_engine == "llama.cpp" &&
                              config_.speculative_config.is_object() &&
                              config_.speculative_config.value("method", "") == "auto";
      if (prepared) {
        estimate = prepared->estimate;
        eligible = prepared->eligible;
        live = std::move(prepared->live);
        probe_ms = prepared->probe_ms;
        const auto snapshot = runtime_support::SnapshotReplicaHealth(config_);
        if (std::find(snapshot.ready_upstreams.begin(), snapshot.ready_upstreams.end(), lease) !=
            snapshot.ready_upstreams.end())
          upstream = runtime_support::ParseUpstreamUrl(lease);
      } else if (!config_.replica_upstreams.empty() && request.method == "POST" &&
          (request.path.rfind("/v1/chat/completions", 0) == 0 ||
           (auto_draft && request.path.rfind("/v1/completions", 0) == 0))) {
        const auto snapshot = runtime_support::SnapshotReplicaHealth(config_);
        auto candidates = snapshot.ready_upstreams;
        if (!excluded_replicas.empty()) {
          std::erase_if(candidates, [&](const auto& candidate) {
            return excluded_replicas.contains(runtime_support::ParseUpstreamUrl(candidate).host);
          });
        }
        if (auto_draft) {
          candidates = naim::runtime::DraftCandidates(
              config_.speculative_config, config_.replica_upstreams, candidates, request.body);
        }
        eligible = candidates.size();
        const bool verify = isolated && config_.enable_prefix_caching;
        if (verify && !candidates.empty()) {
          const auto start = std::chrono::steady_clock::now();
          live = ReadSlots(affinity_router_, candidates, request.body, slots);
          probe_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - start).count();
        }
        if (verify && request.path == "/v1/chat/completions") {
          if (auto hit = ResidentWarmup(affinity_router_, live, request.body)) {
            response_started = true;
            runtime_support::SendResponse(client_fd, *hit);
            std::osyncstream(std::clog) << "infer warmup resident probe_ms=" << probe_ms << '\n';
            return;
          }
        }
        lease = affinity_router_.Acquire(candidates, request.body, slots, &ticket, &estimate,
                                         isolated, config_.enable_prefix_caching,
                                         verify ? &live : nullptr, shadow_dispatch);
        if (!lease.empty()) {
          try {
            upstream = runtime_support::ParseUpstreamUrl(lease);
          } catch (const std::exception&) {
            upstream.reset();
          }
        }
      } else {
        upstream = runtime_support::ResolveRuntimeUpstreamTarget(config_);
      }
      if (prepare_dispatch) {
        response_started = true;
        if (!upstream || lease.empty()) {
          runtime_support::SendErrorResponse(client_fd, 503, "no replica available for dispatch");
          return;
        }
        const auto nonce = shadow_dispatch ? "" : naim::RandomTokenBase64(18);
        if (!shadow_dispatch) {
          const auto now = std::chrono::steady_clock::now();
          const bool stored = [&] {
            std::lock_guard lock(dispatch_plans_mutex_);
            return !nonce.empty() && dispatch_plans_.size() < 128 &&
                dispatch_plans_.emplace(reservation->second, DispatchPlan{
                    lease, upstream->host, dispatch_digest, nonce, ticket, estimate, std::move(live),
                    eligible, probe_ms, now + std::chrono::seconds(2)}).second;
          }();
          if (!stored) {
            runtime_support::SendErrorResponse(client_fd, 503, "dispatch preview unavailable");
            return;
          }
          ticket = 0;
        }
        runtime_support::SendResponse(client_fd, SimpleResponse{200, "application/json",
            nlohmann::json{{"replica", upstream->host}, {"nonce", nonce}}.dump()});
        return;
      }
      bool proxied = false;
      std::string timings;
      const auto dispatch = std::chrono::steady_clock::now();
      std::optional<ReplicaAffinityRouter::PromptTiming> timing;
      proxied = upstream.has_value() &&
                runtime_support::ProxyHttpRequest(
                    config_, client_fd, request_data, *upstream,
                    lease.empty() ? nullptr : &timings, &response_started);
      if (proxied && !timings.empty()) {
        timing = ReplicaAffinityRouter::ParseTimings(timings);
        if (timing) {
          const auto elapsed = std::chrono::duration<double, std::milli>(
              std::chrono::steady_clock::now() - dispatch).count();
          affinity_router_.Observe(lease, request.body.size(), *timing, elapsed, ticket);
        }
      }
      route_lease.Finish(timing.has_value());
      if (!lease.empty()) {
        // Compare routing hints with engine measurements. Never log the body,
        // user scope, proof, URL or prefix hashes.
        const auto& workers = config_.replica_upstreams;
        const auto worker = std::find(workers.begin(), workers.end(), lease) - workers.begin();
        std::osyncstream(std::clog)
            << "[naim-infer] route ticket=" << ticket << " worker=" << worker
            << " eligible=" << eligible << " slots=" << slots
            << " probes=" << live.size() << " probe_ms=" << probe_ms
            << " shadow_contains_chosen=" << (estimate.shadow_contains_chosen
                                                  ? int(*estimate.shadow_contains_chosen) : -1)
            << " shortlist_fallback=" << int(estimate.shortlist_fallback)
            << " busy=" << (live.contains(lease) ? static_cast<int>(live.at(lease).busy) : -1)
            << " interactive=" << (live.contains(lease) ? int(live.at(lease).interactive) : -1)
            << " reserved=" << (live.contains(lease) ? static_cast<int>(live.at(lease).reserved) : -1)
            << " available=" << (live.contains(lease) ? static_cast<int>(live.at(lease).available) : -1)
            << " prefix_bytes=" << estimate.prefix_bytes
            << " service_ms=" << estimate.service_ms
            << " wait_ms=" << estimate.wait_ms
            << " idle_workers=" << std::count_if(live.begin(), live.end(), [](const auto& entry) {
                 return entry.second.busy == 0 && entry.second.available > 0;
               })
            << " cost_ms=" << estimate.cost_ms.value_or(-1)
            << " calibrated_idle_cost_ms=" << estimate.idle_cost_ms.value_or(-1)
            << " considered_reservation_ms=" << estimate.reserved_compute_ms
            << " cached=" << (timing ? timing->cached_tokens : -1)
            << " evaluated=" << (timing ? timing->prompt_tokens : -1)
            << " elapsed_ms="
            << std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - dispatch).count()
            << '\n';
      }
      if (!proxied) {
        std::cerr << "[naim-infer] dynamic proxy failed path=" << request.path;
        if (upstream.has_value()) {
          std::cerr << " upstream=" << upstream->host << ":" << upstream->port;
        } else {
          std::cerr << " upstream=(unresolved)";
        }
        std::cerr << " replica_upstreams=" << config_.replica_upstreams.size();
        std::cerr << std::endl;
        if (!response_started) {
          response_started = true;
          runtime_support::SendErrorResponse(client_fd, 503, "upstream runtime is unavailable");
        }
      }
    } else if (upstream_.has_value()) {
      if (llama_server_worker_) {
        if (const auto measured =
                runtime_support::MeasureLlamaChatTokens(
                    request, *upstream_, client_fd, render_first_)) {
          response_started = true;
          runtime_support::SendResponse(client_fd, *measured);
          return;
        }
      }
      if (!runtime_support::ProxyHttpRequest(
              config_, client_fd, request_data, *upstream_, nullptr, &response_started) &&
          !response_started) {
        response_started = true;
        runtime_support::SendErrorResponse(client_fd, 503, "upstream runtime is unavailable");
      }
    } else {
      if (runtime_support::RequestWantsStream(request)) {
        response_started = true;
        runtime_support::HandleStreamingChatRequest(client_fd, config_, request, engine_);
      } else {
        const SimpleResponse response =
            runtime_support::HandleLocalRequest(config_, request, service_name_, engine_);
        response_started = true;
        runtime_support::SendResponse(client_fd, response);
      }
    }
  } else {
    const int status_code =
        naim::core::BoundedHttpReadStatusCode(read_result.status);
    if (status_code != 0) {
      response_started = true;
      runtime_support::SendErrorResponse(client_fd, status_code,
                                         read_result.message);
    }
  }
}

}  // namespace naim::infer
