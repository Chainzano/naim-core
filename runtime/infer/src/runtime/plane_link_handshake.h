#pragma once

#include <chrono>
#include <string>

namespace naim::infer::plane_link {

// Both directions of one handshake use the same monotonic deadline.
using Deadline = std::chrono::steady_clock::time_point;
bool SendLine(int fd, const std::string& data, Deadline deadline);
bool ReadLine(int fd, std::string* line, Deadline deadline);

}  // namespace naim::infer::plane_link
