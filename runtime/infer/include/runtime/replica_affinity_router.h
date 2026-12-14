#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace naim::infer {

// The gateway infer of llama.cpp replicas sends a chat request to the
// replica that already has the longest prefix of its prompt. llama-server
// reuses the longest common prefix of a slot or of its prompt cache, but only
// on its own replica: a conversation that changes replica prefills its whole
// prompt again.
//
// The router keeps a bounded record: the hash of each message prefix of a
// routed request and the replica that received it. A request with a known
// prefix goes to that replica, unless the replica has kBusyRequests open
// requests and another replica has fewer. A request with no known prefix
// goes to the replica with the fewest open requests (in turn on a tie).
class ReplicaAffinityRouter final {
 public:
  static constexpr int kBusyRequests = 4;

  explicit ReplicaAffinityRouter(std::size_t capacity = 16384);

  // Chooses one of the routable base URLs (not empty) for the request body
  // and counts it as open until Release.
  std::string Acquire(const std::vector<std::string>& routable,
                      const std::string& body);
  void Release(const std::string& upstream);

  // The hashes of the message prefixes of a chat request body: one for each
  // message, after the tools. Empty for a body that is not a chat request.
  std::vector<std::uint64_t> PrefixHashes(const std::string& body) const;

 private:
  struct Owner {
    std::string upstream;
    std::uint64_t stamp = 0;
  };

  void Remember(const std::vector<std::uint64_t>& hashes,
                const std::string& upstream);

  std::mutex mutex_;
  std::size_t capacity_;
  std::unordered_map<std::uint64_t, Owner> owners_;
  std::deque<std::pair<std::uint64_t, std::uint64_t>> order_;
  std::unordered_map<std::string, int> open_;
  std::uint64_t stamp_ = 0;
  std::uint64_t turn_ = 0;
};

}  // namespace naim::infer
