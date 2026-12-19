#pragma once

#include <filesystem>
#include <string>

namespace naim::client {

struct UploadRequest {
  std::filesystem::path file;
  // The storage node for a new upload.
  std::string node_name = {};
  // The upload to continue. Empty: start a new upload.
  std::string upload_id = {};
};

}  // namespace naim::client
