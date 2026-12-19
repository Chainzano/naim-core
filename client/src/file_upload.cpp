#include "naim/client/file_upload.h"

#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <system_error>
#include <thread>
#include <utility>

#include "naim/client/client_request_error.h"
#include "naim/client/client_transport_error.h"
#include "naim/client/upload_error.h"

namespace naim::client {

namespace {

using nlohmann::json;

// The controller says how large a part can be. The memory holds some copies of
// one part, so it has a limit also here.
constexpr std::uint64_t kMaxPartBytes = 64 * 1024 * 1024;
// A controller that does not answer must not stop the caller for ever. The
// storage node pauses an upload that gets no part for one minute.
constexpr std::chrono::milliseconds kRequestTimeout = std::chrono::minutes{2};

}  // namespace

FileUpload::FileUpload(const Client& client, UploadHandler& handler, UploadRequest request,
                       const std::chrono::milliseconds poll_interval)
    : client_(client),
      handler_(handler),
      request_(std::move(request)),
      poll_interval_(poll_interval) {}

UploadStatus FileUpload::Run() {
  OpenFile();
  try {
    StartOrFind();
    Report();
    if (status_.state != "completed") {
      CheckConfirmedBytes();
      SendParts();
      Finish();
    }
  } catch (...) {
    Pause();
    if (!ended_by_handler_) {
      throw;
    }
    // The exception is that of Report.
    Update("training.uploads.read");
    if (Active()) {
      throw UploadError("The controller did not pause the upload.");
    }
  }
  return status_;
}

void FileUpload::OpenFile() {
  std::error_code size_error;
  std::error_code time_error;
  file_size_ = std::filesystem::file_size(request_.file, size_error);
  file_time_ = std::filesystem::last_write_time(request_.file, time_error);
  if (!size_error && !time_error) {
    file_.open(request_.file, std::ios::binary);
  }
  if (!file_.is_open()) {
    throw ClientRequestError("Cannot read the file.");
  }
  if (file_size_ == 0) {
    throw ClientRequestError("The file is empty.");
  }
}

void FileUpload::StartOrFind() {
  const auto utf8 = request_.file.filename().u8string();
  const std::string name(utf8.begin(), utf8.end());
  if (request_.upload_id.empty()) {
    started_ = true;
    Update("training.uploads.create", {},
           {{"node_name", request_.node_name}, {"file_name", name}, {"size_bytes", file_size_}});
    return;
  }
  status_.id = request_.upload_id;
  Update("training.uploads.read");
  if (file_name_ != name || status_.size_bytes != file_size_) {
    throw UploadError("The upload is for a file with another name or size.");
  }
  if (status_.state == "cancelled" || status_.state == "expired") {
    throw UploadError("The upload ended with the state " + status_.state +
                      ". Start a new upload.");
  }
  started_ = true;
  if (Active()) {
    // Another program can still send this upload.
    Update("training.uploads.command", "pause");
  }
}

void FileUpload::CheckConfirmedBytes() {
  while (hash_bytes_ < status_.confirmed_bytes) {
    ReadPart(status_.confirmed_bytes);
    Report();
  }
  if (hash_.Hex() != prefix_sha256_) {
    throw UploadError("The file is different from the bytes that the storage node confirmed.");
  }
  if (!Active()) {
    Update("training.uploads.command", "resume");
    Report();
  }
}

void FileUpload::SendParts() {
  while (hash_bytes_ < file_size_) {
    CheckProgress();
    const auto part = ReadPart(file_size_);
    const auto prefix = hash_.Hex();
    Update("training.uploads.command", "chunk",
           {{"offset", hash_bytes_ - part.size()},
            {"sha256", Sha256::Of(part)},
            {"prefix_sha256", prefix},
            {"data_base64", Base64(part)}});
    while (status_.confirmed_bytes < hash_bytes_) {
      Poll();
    }
  }
}

void FileUpload::CheckProgress() const {
  if (status_.confirmed_bytes != hash_bytes_ || prefix_sha256_ != hash_.Hex()) {
    throw UploadError("Another program changed this upload.");
  }
}

void FileUpload::CheckFile() const {
  std::error_code size_error;
  std::error_code time_error;
  const bool same =
      std::filesystem::file_size(request_.file, size_error) == file_size_ &&
      std::filesystem::last_write_time(request_.file, time_error) == file_time_;
  if (!same || size_error || time_error) {
    throw UploadError("The file changed during the upload.");
  }
}

void FileUpload::Finish() {
  CheckProgress();
  CheckFile();
  const auto sha256 = hash_.Hex();
  if (status_.state != "checking") {
    Update("training.uploads.command", "finish", {{"sha256", sha256}});
    Report();
  }
  while (status_.state != "completed") {
    Poll();
  }
  if (status_.sha256 != sha256) {
    throw UploadError("The saved file is different from the sent file.");
  }
}

std::string FileUpload::ReadPart(const std::uint64_t end) {
  std::string part(static_cast<std::size_t>(std::min(part_bytes_, end - hash_bytes_)), '\0');
  file_.read(part.data(), static_cast<std::streamsize>(part.size()));
  CheckFile();
  if (static_cast<std::size_t>(file_.gcount()) != part.size()) {
    throw UploadError("Cannot read the file.");
  }
  hash_.Update(part);
  hash_bytes_ += part.size();
  return part;
}

void FileUpload::Update(const std::string& operation, const std::string& action,
                        const json& body) {
  ClientRequest request{.operation = operation, .timeout = kRequestTimeout};
  if (!status_.id.empty()) {
    request.arguments["id"] = status_.id;
  }
  if (!action.empty()) {
    request.arguments["action"] = action;
  }
  if (operation != "training.uploads.read") {
    request.body = body;
  }
  const auto response = client_.Call(request);
  const auto answer = response.Json();
  if (!response.Succeeded()) {
    const bool has_text = answer.is_object() && answer.contains("message") &&
                          answer.at("message").is_string();
    throw UploadError("The controller refused the upload (HTTP status " +
                      std::to_string(response.status) + ")" +
                      (has_text ? ": " + answer.at("message").get<std::string>() : "."));
  }
  try {
    const auto& upload = answer.at("upload");
    status_ = {.id = upload.at("id"),
               .state = upload.at("status"),
               .confirmed_bytes = upload.at("committed_offset"),
               .size_bytes = upload.at("size_bytes"),
               .source_path = upload.value("source_path", std::string{}),
               .sha256 = upload.value("sha256", std::string{})};
    file_name_ = upload.at("file_name");
    prefix_sha256_ = upload.at("prefix_sha256");
    error_ = upload.value("error", std::string{});
    part_bytes_ = upload.at("max_chunk_bytes");
  } catch (const json::exception&) {
    throw ClientTransportError("The controller gave no state of the upload.");
  }
  if (part_bytes_ == 0 || part_bytes_ > kMaxPartBytes ||
      status_.confirmed_bytes > status_.size_bytes) {
    throw ClientTransportError("The controller gave a wrong state of the upload.");
  }
}

void FileUpload::Poll() {
  std::this_thread::sleep_for(poll_interval_);
  Update("training.uploads.read");
  if (!Active() && status_.state != "completed") {
    throw UploadError("The upload stopped with the state " + status_.state +
                      (error_.empty() ? "." : ": " + error_));
  }
  Report();
}

void FileUpload::Pause() const {
  // The last known state can be old, for example if the answer to "resume" was
  // lost. The controller accepts a second pause.
  if (!started_ || status_.id.empty() || status_.state == "completed" ||
      status_.state == "cancelled" || status_.state == "expired") {
    return;
  }
  try {
    client_.Call({.operation = "training.uploads.command",
                  .arguments = {{"id", status_.id}, {"action", "pause"}},
                  .body = json::object(),
                  .timeout = kRequestTimeout});
  } catch (const std::exception&) {
    // The caller gets the first error. The storage node pauses an upload that
    // gets no part for one minute.
  }
}

void FileUpload::Report() {
  if (!handler_.OnProgress(status_)) {
    ended_by_handler_ = true;
    throw UploadError("The handler paused the upload.");
  }
}

bool FileUpload::Active() const {
  return status_.state == "uploading" || status_.state == "checking";
}

std::string FileUpload::Base64(const std::string_view bytes) {
  // With one more byte for the zero that the function writes.
  std::string text(4 * ((bytes.size() + 2) / 3) + 1, '\0');
  const auto size = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(text.data()),
                                    reinterpret_cast<const unsigned char*>(bytes.data()),
                                    static_cast<int>(bytes.size()));
  text.resize(static_cast<std::size_t>(size));
  return text;
}

}  // namespace naim::client
