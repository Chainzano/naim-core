#pragma once

#include <cstdint>
#include <string>

namespace naim::client {

// The state of an upload on the controller.
struct UploadStatus {
  std::string id;
  // "uploading", "checking", "paused", "failed", "completed", "cancelled" or
  // "expired".
  std::string state;
  // The bytes that the storage node saved.
  std::uint64_t confirmed_bytes = 0;
  std::uint64_t size_bytes = 0;
  // Only of a completed upload: the file on the storage node.
  std::string source_path;
  std::string sha256;
};

}  // namespace naim::client
