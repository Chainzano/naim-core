#include "naim/execution/workspace_file_protocol.h"
#include "naim/execution/detail/file_transfer_store.h"
#include "naim/execution/detail/path_codec.h"
#include <algorithm>
#include <array>
#include <openssl/rand.h>
#include <stdexcept>

namespace naim::execution {
// A control frame is at most 1 MiB on the native secure route. Keep room for
// JSON, Base64 and the signed envelope. Larger files need the chunked route.
constexpr auto control_file_bytes = workspace_control_file_bytes;
namespace {
constexpr auto operations = std::to_array<std::pair<std::string_view, bool>>(
    {{"file_read", false},
     {"file_checkpoint_list", false},
     {"file_policy", false},
     {"file_checkpoint", false},
     {"file_save", true},
     {"file_receipt", false},
     {"file_abandon", true},
     {"file_download_begin", false},
     {"file_download_part", false},
     {"file_download_release", false},
     {"file_upload_begin", true},
     {"file_upload_part", true},
     {"file_upload_commit", true},
     {"file_upload_abort", true}});
}
bool is_workspace_file_operation(std::string_view operation) {
  return std::any_of(
      operations.begin(), operations.end(),
      [&](const auto &entry) { return entry.first == operation; });
}
bool workspace_file_operation_requires_write(std::string_view operation) {
  for (const auto &[name, changing] : operations)
    if (name == operation)
      return changing;
  throw std::invalid_argument("Unknown workspace file operation");
}
std::string workspace_file_content_sha256(std::string_view bytes) {
  return detail::file_content_sha256(bytes);
}
namespace {
std::uint64_t number(const Json &request, const char *field,
                     std::uint64_t maximum) {
  const auto &value = request.at(field);
  if (!value.is_number_integer() ||
      (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) ||
      value.get<std::uint64_t>() > maximum)
    throw std::runtime_error(std::string("Invalid file transfer field: ") +
                             field);
  return value.get<std::uint64_t>();
}
std::string transfer_nonce() {
  std::array<unsigned char, 16> bytes{};
  if (RAND_bytes(bytes.data(), bytes.size()) != 1)
    throw std::runtime_error("File transfer entropy is unavailable");
  constexpr char hex[] = "0123456789abcdef";
  std::string value;
  for (const auto byte : bytes) {
    value += hex[byte >> 4];
    value += hex[byte & 15];
  }
  return value;
}
std::optional<unsigned> permissions(const Json &request) {
  if (!request.contains("permissions") || request.at("permissions").is_null())
    return {};
  return static_cast<unsigned>(number(request, "permissions", 0777));
}
Json transfer_json(const FileTransferInfo &info,
                   const WorkspaceFileLimits &limits) {
  return Json{{"transferId", info.id},
              {"path", info.path},
              {"revision", info.revision},
              {"sha256", info.sha256},
              {"sourceId", info.source_id},
              {"size", info.size},
              {"received", info.received},
              {"exists", info.exists},
              {"upload", info.upload},
              {"closed", info.closed},
              {"permissions",
               info.permissions ? Json(*info.permissions) : Json(nullptr)},
              {"chunkBytes", limits.transfer_chunk_bytes}};
}
Json file_version(WorkspaceFiles &owner, const FileVersion &value,
                  FileTransferSource source, const std::string &resource) {
  if (value.bytes.size() <= control_file_bytes)
    return Json{{"revision", value.revision},
                {"contentBase64", encode_binary_base64(value.bytes)},
                {"exists", value.exists},
                {"permissions",
                 value.permissions ? Json(*value.permissions) : Json(nullptr)}};
  // The snapshot owner obtains the source itself. It never accepts a client
  // version as proof of an observed file or a historical save.
  return transfer_json(owner.BeginDownload(transfer_nonce(), source, resource),
                       owner.Limits());
}
FileUploadRequest upload_request(WorkspaceFiles &owner, const Json &request) {
  return {request.at("operationId").get<std::string>(),
          request.at("expectedRevision").get<std::string>(),
          request.at("sha256").get<std::string>(),
          number(request, "size", owner.Limits().file_bytes),
          request.at("exists").get<bool>(),
          permissions(request)};
}
void receipt_json(WorkspaceFiles &owner, Json &result,
                  const FileSaveReceipt &receipt) {
  result["operationId"] = receipt.operation_id;
  result["resourceId"] = receipt.resource_id;
  result["executionFinished"] = receipt.execution_finished;
  result["effect"] = receipt.effect == FileSaveEffect::Applied ? "applied"
                     : receipt.effect == FileSaveEffect::NotApplied
                         ? "not_applied"
                         : "unknown";
  result["message"] = receipt.error;
  if (receipt.readback) {
    try {
      result["file"] =
          file_version(owner, *receipt.readback, FileTransferSource::Receipt,
                       receipt.operation_id);
    } catch (const std::exception &error) {
      // An unavailable snapshot cannot erase a known historical effect.
      result["readbackError"] = error.what();
    }
  }
}
} // namespace
Json workspace_file_operation(WorkspaceFiles &owner,
                              const std::string &operation,
                              const Json &request) {
  Json result{{"status", "ok"},
              {"controlFileBytes", control_file_bytes},
              {"fileBytes", owner.Limits().file_bytes}};
  if (operation == "file_policy") {
    result["policy"] = owner.StoragePolicy();
  } else if (operation == "file_checkpoint_list") {
    result.update(owner.Checkpoints(
        detail::path_from_bytes(request.at("path").get<std::string>()),
        request.value("cursor", std::string{}),
        request.contains("count") ? number(request, "count", 200) : 32));
  } else if (operation == "file_read") {
    const auto path = request.at("path").get<std::string>();
    result["file"] =
        file_version(owner, owner.Read(detail::path_from_bytes(path)),
                     FileTransferSource::Current, path);
  } else if (operation == "file_checkpoint") {
    const auto id = request.at("operationId").get<std::string>();
    result["file"] = file_version(owner, owner.Checkpoint(id),
                                  FileTransferSource::Checkpoint, id);
  } else if (operation == "file_save" || operation == "file_receipt" ||
             operation == "file_abandon") {
    FileSaveReceipt receipt;
    if (operation == "file_receipt") {
      receipt = owner.Receipt(request.at("operationId").get<std::string>());
    } else {
      const FileSaveRequest save{
          request.at("operationId").get<std::string>(),
          request.at("expectedRevision").get<std::string>(),
          decode_binary_base64(request.at("contentBase64").get<std::string>()),
          request.at("exists").get<bool>(), permissions(request)};
      const auto path = request.at("path").get<std::string>();
      receipt = operation == "file_save"
                    ? owner.Save(detail::path_from_bytes(path), save)
                    : owner.Abandon(detail::path_from_bytes(path), save);
    }
    receipt_json(owner, result, receipt);
  } else if (operation == "file_download_begin") {
    result["file"] = transfer_json(
        owner.BeginDownload(transfer_nonce(), FileTransferSource::Current,
                            request.at("path").get<std::string>()),
        owner.Limits());
  } else if (operation == "file_download_part") {
    const auto part = owner.Download(
        request.at("transferId").get<std::string>(),
        number(request, "offset", owner.Limits().file_bytes),
        number(request, "count", owner.Limits().transfer_chunk_bytes));
    result["transfer"] = transfer_json(part.transfer, owner.Limits());
    result["offset"] = part.offset;
    result["contentBase64"] = encode_binary_base64(part.bytes);
  } else if (operation == "file_download_release") {
    owner.ReleaseDownload(request.at("transferId").get<std::string>());
  } else if (operation == "file_upload_begin") {
    result["transfer"] = transfer_json(
        owner.BeginUpload(
            detail::path_from_bytes(request.at("path").get<std::string>()),
            upload_request(owner, request)),
        owner.Limits());
  } else if (operation == "file_upload_part") {
    result["transfer"] = transfer_json(
        owner.Upload(request.at("operationId").get<std::string>(),
                     number(request, "offset", owner.Limits().file_bytes),
                     decode_binary_base64(
                         request.at("contentBase64").get<std::string>())),
        owner.Limits());
  } else if (operation == "file_upload_commit") {
    receipt_json(
        owner, result,
        owner.CommitUpload(request.at("operationId").get<std::string>()));
  } else if (operation == "file_upload_abort") {
    receipt_json(owner, result,
                 owner.AbortUpload(detail::path_from_bytes(
                                       request.at("path").get<std::string>()),
                                   upload_request(owner, request)));
  } else {
    throw std::runtime_error("Unsupported native file operation");
  }
  return result;
}
} // namespace naim::execution
