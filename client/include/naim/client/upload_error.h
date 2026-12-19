#pragma once

#include <stdexcept>

namespace naim::client {

// The upload of a file stopped. The controller keeps the confirmed bytes, if
// the upload did not end. The text can have the message of the controller.
class UploadError final : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

}  // namespace naim::client
