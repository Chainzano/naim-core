#include "naim/control/host/runtime_proxy_stream.h"

#include <stdexcept>
#include <thread>

#include "naim/control/host/runtime_proxy_queue.h"
#include "naim/http/scoped_interaction_client_cancellation.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

namespace {

constexpr auto kPollInterval = std::chrono::milliseconds(50);
constexpr std::size_t kMaxParts = 128;
constexpr std::size_t kMaxEncodedPartBytes = 11000;
constexpr std::size_t kMaxStreamBytes = 4 * 1024 * 1024;

}  // namespace

RuntimeProxyStream::RuntimeProxyStream(const std::string& db_path,
                                       const RuntimeProxyRequest& request)
    : store_(db_path) {
  if (db_path.empty() || request.target.node_name.empty() ||
      !RuntimeProxyQueue::IsNodeLocal(request.target.host)) {
    throw std::runtime_error("invalid hostd streaming route");
  }
  store_.Initialize();
  const auto assignment_id = RuntimeProxyQueue::Enqueue(store_, request, true);
  if (!assignment_id.has_value()) {
    throw std::runtime_error("failed to queue runtime stream");
  }
  assignment_id_ = *assignment_id;
  deadline_ = std::chrono::steady_clock::now() + request.timeout;
}

std::string RuntimeProxyStream::Read() {
  while (!closed_ && std::chrono::steady_clock::now() < deadline_) {
    ScopedInteractionClientCancellation::Check();
    const auto current = store_.LoadHostAssignment(assignment_id_);
    if (!current || current->status == naim::HostAssignmentStatus::Failed) {
      throw std::runtime_error("hostd runtime stream failed");
    }
    const bool applied = current->status == naim::HostAssignmentStatus::Applied;
    if (current->progress_json == last_progress_ && !applied) {
      std::this_thread::sleep_for(kPollInterval);
      continue;
    }
    last_progress_ = current->progress_json;
    const auto progress = json::parse(current->progress_json, nullptr, false);
    if (progress.is_object() && progress.contains("stream")) {
      const auto& stream = progress.at("stream");
      const auto bytes = NewBytes(stream);
      if (!bytes.empty()) {
        return bytes;
      }
      if (stream.value("complete", false)) {
        if (stream.at("last_sequence") != sequence_) {
          throw std::runtime_error("incomplete hostd runtime stream");
        }
        return {};
      }
    }
    if (applied) {
      throw std::runtime_error("hostd runtime did not return a complete stream");
    }
    std::this_thread::sleep_for(kPollInterval);
  }
  throw std::runtime_error("timed out waiting for hostd runtime stream");
}

void RuntimeProxyStream::Close() {
  if (closed_) {
    return;
  }
  closed_ = true;
  // Allow hostd to commit its terminal state after the final SSE frame.
  auto current = store_.LoadHostAssignment(assignment_id_);
  const auto settle = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
  while (current && current->status == naim::HostAssignmentStatus::Claimed &&
         std::chrono::steady_clock::now() < settle) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    current = store_.LoadHostAssignment(assignment_id_);
  }
  if (current && (current->status == naim::HostAssignmentStatus::Claimed ||
                  current->status == naim::HostAssignmentStatus::Pending)) {
    store_.UpdateHostAssignmentStatus(assignment_id_, naim::HostAssignmentStatus::Failed,
                                      "runtime stream closed");
  }
  store_.CompactCompletedProxyAssignmentPayload(assignment_id_);
}

std::string RuntimeProxyStream::NewBytes(const json& stream) {
  if (stream.at("version") != 1 || !stream.at("chunks").is_array() ||
      stream.at("chunks").size() > kMaxParts) {
    throw std::runtime_error("invalid hostd stream envelope");
  }
  std::string result;
  for (const auto& chunk : stream.at("chunks")) {
    const auto sequence = chunk.at("seq").get<std::uint64_t>();
    if (sequence <= sequence_) {
      continue;
    }
    if (sequence != sequence_ + 1) {
      throw std::runtime_error("hostd stream sequence gap");
    }
    const auto encoded = chunk.at("bytes").get<std::string>();
    if (encoded.size() > kMaxEncodedPartBytes) {
      throw std::runtime_error("hostd stream chunk exceeds limit");
    }
    const auto bytes = naim::DecodeBytesBase64(encoded);
    bytes_ += bytes.size();
    if (bytes_ > kMaxStreamBytes) {
      throw std::runtime_error("hostd stream exceeds limit");
    }
    result.append(bytes.begin(), bytes.end());
    sequence_ = sequence;
  }
  return result;
}

}  // namespace naim::controller
