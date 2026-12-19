#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>

#include "naim/client/client.h"
#include "naim/client/sha256.h"
#include "naim/client/upload_handler.h"
#include "naim/client/upload_request.h"
#include "naim/client/upload_status.h"

namespace naim::client {

// Sends one file to a storage node in parts. The storage node confirms each
// part before the next one. An upload that stopped continues from its confirmed
// bytes: make a new object with its id.
class FileUpload final {
 public:
  // `client` and `handler` must live longer than this object. `poll_interval`
  // is the time between two questions about the progress.
  FileUpload(const Client& client, UploadHandler& handler, UploadRequest request,
             std::chrono::milliseconds poll_interval = std::chrono::milliseconds{250});

  // Call it one time. It gives a completed upload, or the last state if the
  // handler pauses it: "paused", or the state of an upload that ended at the
  // same time. Each request has a limit of two minutes. It does not compare the
  // content of the file with an upload that was completed before. Throws
  // UploadError, ClientRequestError or ClientTransportError. After an error it
  // pauses the upload if it can. The handler got the id of the upload, which is
  // necessary to continue it.
  UploadStatus Run();

 private:
  void OpenFile();
  void StartOrFind();
  // Compares the file with the confirmed bytes.
  void CheckConfirmedBytes();
  void SendParts();
  void Finish();
  // Throws if another program sends bytes of this upload.
  void CheckProgress() const;
  // Throws if the size or the time of the file changed.
  void CheckFile() const;
  // Reads the next part, but not after `end`.
  std::string ReadPart(std::uint64_t end);

  // Sends the request and takes the state of the upload from the answer.
  void Update(const std::string& operation, const std::string& action = {},
              const nlohmann::json& body = nlohmann::json::object());
  // Waits, reads the state and reports it. Throws UploadError if the upload
  // stopped.
  void Poll();
  // It does not throw.
  void Pause() const;
  // Throws if the handler pauses the upload.
  void Report();
  bool Active() const;
  static std::string Base64(std::string_view bytes);

  const Client& client_;
  UploadHandler& handler_;
  UploadRequest request_;
  std::chrono::milliseconds poll_interval_;
  std::ifstream file_;
  std::uint64_t file_size_ = 0;
  std::filesystem::file_time_type file_time_;
  // This object started the upload or continues it, so it can pause it.
  bool started_ = false;
  // Of the first hash_bytes_ bytes of the file.
  Sha256 hash_;
  std::uint64_t hash_bytes_ = 0;
  UploadStatus status_;
  // The values of the last answer that are not in status_.
  std::string file_name_;
  std::string prefix_sha256_;
  std::string error_;
  std::uint64_t part_bytes_ = 0;
  bool ended_by_handler_ = false;
};

}  // namespace naim::client
