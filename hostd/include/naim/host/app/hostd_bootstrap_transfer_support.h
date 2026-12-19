#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

#include "naim/host/app/hostd_command_support.h"
#include "naim/host/app/hostd_file_support.h"
#include "naim/host/app/hostd_reporting_support.h"
#include "naim/host/backend/hostd_backend.h"
#include "naim/runtime/hugging_face_download.h"

namespace naim::hostd {

class HostdBootstrapTransferSupport final {
 public:
  HostdBootstrapTransferSupport(
      const HostdCommandSupport& command_support,
      const HostdFileSupport& file_support,
      const HostdReportingSupport& reporting_support,
      const HuggingFaceSettings& hugging_face);

  std::optional<std::uintmax_t> FileSizeIfExists(const std::string& path) const;
  std::optional<std::uintmax_t> ProbeContentLength(const std::string& source_url) const;
  bool CheckFileSha256Hex(const std::string& path, const std::string& expected_hex) const;
  void CopyFileWithProgress(
      const std::string& source_path,
      const std::string& target_path,
      HostdBackend* backend,
      const std::optional<int>& assignment_id,
      const std::string& plane_name,
      const std::string& node_name,
      std::size_t part_index = 0,
      std::size_t part_count = 1,
      std::uintmax_t aggregate_prefix = 0,
      const std::optional<std::uintmax_t>& aggregate_total = std::nullopt) const;
  // `transport` applies to Hugging Face URLs (see hugging_face_download.h).
  // With `stoppable`, the operator can stop the download of the assignment.
  // Then the result is false. With the "http" transport, the partial file
  // stays, and a later download continues from it.
  bool DownloadFileWithProgress(
      const std::string& source_url,
      const std::string& target_path,
      HostdBackend* backend,
      const std::optional<int>& assignment_id,
      const std::string& plane_name,
      const std::string& node_name,
      std::size_t part_index = 0,
      std::size_t part_count = 1,
      std::uintmax_t aggregate_prefix = 0,
      const std::optional<std::uintmax_t>& aggregate_total = std::nullopt,
      const std::string& transport = std::string(naim::kHuggingFaceXetTransport),
      bool stoppable = false) const;

 private:
  static std::string NormalizeLowercase(std::string value);
  // NAIM_CURL_PATH can replace /usr/bin/curl, for example in tests.
  static std::string CurlPath();
  static int StartProcessGroup(const std::string& command);
  static void StopProcessGroup(int process_id);
  static bool MayContinueDownload(HostdBackend* backend, int assignment_id);
  std::string ComputeFileSha256Hex(const std::string& path) const;
  void PublishAssignmentProgress(
      HostdBackend* backend,
      const std::optional<int>& assignment_id,
      const std::string& phase,
      const std::string& title,
      const std::string& detail,
      int percent,
      const std::string& plane_name,
      const std::string& node_name,
      const std::optional<std::uintmax_t>& bytes_done = std::nullopt,
      const std::optional<std::uintmax_t>& bytes_total = std::nullopt) const;

  const HostdCommandSupport& command_support_;
  const HostdFileSupport& file_support_;
  const HostdReportingSupport& reporting_support_;
  const HuggingFaceSettings& hugging_face_;
};

}  // namespace naim::hostd
