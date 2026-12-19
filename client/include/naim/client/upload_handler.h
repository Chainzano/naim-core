#pragma once

#include "naim/client/upload_status.h"

namespace naim::client {

// Takes the progress of FileUpload, in the thread of the caller.
class UploadHandler {
 public:
  virtual ~UploadHandler() = default;

  // The client calls it when the upload starts, after each question about the
  // progress and after each part of the file that it compares. false: pause the
  // upload.
  virtual bool OnProgress(const UploadStatus& status) = 0;
};

}  // namespace naim::client
