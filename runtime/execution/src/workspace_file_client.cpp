#include "naim/execution/workspace_file_client.h"
#include <algorithm>
#include <stdexcept>

namespace naim::execution {
namespace {
Json invoke(const WorkspaceFileExchange &exchange, const std::string &operation,
            const Json &request) {
  auto response = exchange(operation, request);
  if (!response.is_object() || response.value("status", std::string{}) != "ok")
    throw std::runtime_error(
        response.is_object()
            ? response.value("message",
                             std::string("The owner returned no file result"))
            : "The owner returned an invalid file result");
  return response;
}
std::uint64_t number(const Json &object, const char *key,
                     std::uint64_t maximum) {
  const auto &value = object.at(key);
  if (!value.is_number_integer() ||
      (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) ||
      value.get<std::uint64_t>() > maximum)
    throw std::runtime_error(std::string("Invalid owner file field: ") + key);
  return value.get<std::uint64_t>();
}
void same_snapshot(const Json &expected, const Json &actual) {
  if (expected.value("permissions", Json()) !=
      actual.value("permissions", Json()))
    throw std::runtime_error("A file part has different permissions");
  for (const auto *key : {"transferId", "path", "revision", "sha256",
                          "sourceId", "size", "exists", "upload", "closed"})
    if (expected.at(key) != actual.at(key))
      throw std::runtime_error("A file part belongs to another snapshot");
}
Json hydrate(const WorkspaceFileExchange &exchange, Json response,
             std::size_t maximum) {
  if (!response.contains("file") || !response.at("file").contains("transferId"))
    return response;
  try {
    const auto descriptor = response.at("file");
    const auto id = descriptor.at("transferId").get<std::string>();
    const auto size = number(descriptor, "size", maximum);
    const auto chunk =
        number(descriptor, "chunkBytes", workspace_control_file_bytes);
    const auto sha = descriptor.at("sha256").get<std::string>();
    if (id.empty() || !chunk || sha.size() != 64 ||
        sha.find_first_not_of("0123456789abcdef") != std::string::npos ||
        descriptor.at("revision").get<std::string>().empty() ||
        descriptor.at("upload").get<bool>() ||
        descriptor.at("closed").get<bool>() ||
        (!descriptor.at("exists").get<bool>() && size))
      throw std::runtime_error("The owner returned an invalid file snapshot");
    std::string content;
    content.reserve(static_cast<std::size_t>(size));
    while (content.size() < size) {
      const auto offset = content.size();
      const auto count = std::min<std::uint64_t>(chunk, size - offset);
      const auto part =
          invoke(exchange, "file_download_part",
                 {{"transferId", id}, {"offset", offset}, {"count", count}});
      same_snapshot(descriptor, part.at("transfer"));
      if (number(part, "offset", size) != offset)
        throw std::runtime_error("The owner returned another file cursor");
      auto bytes =
          decode_binary_base64(part.at("contentBase64").get<std::string>());
      if (bytes.size() != count)
        throw std::runtime_error("The owner returned an incomplete file part");
      content += bytes;
    }
    if (workspace_file_content_sha256(content) != sha)
      throw std::runtime_error("The downloaded file checksum differs");
    response["file"]["contentBase64"] = encode_binary_base64(content);
    // Losing a cleanup acknowledgement cannot invalidate verified file data.
    try {
      invoke(exchange, "file_download_release", {{"transferId", id}});
    } catch (const std::exception &error) {
      response["transferCleanupError"] = error.what();
    }
  } catch (const std::exception &error) {
    response["fileTransfer"] = response.at("file");
    response.erase("file");
    if (response.contains("effect"))
      response["readbackError"] = error.what();
    else {
      response["status"] = "error";
      response["message"] = error.what();
    }
  }
  return response;
}
Json upload_metadata(const Json &request, std::string_view bytes) {
  return {{"operationId", request.at("operationId")},
          {"path", request.at("path")},
          {"expectedRevision", request.at("expectedRevision")},
          {"exists", request.at("exists")},
          {"permissions", request.value("permissions", Json())},
          {"size", bytes.size()},
          {"sha256", workspace_file_content_sha256(bytes)}};
}
void check_upload(const Json &info, const Json &intent) {
  if (info.at("transferId") != intent.at("operationId") ||
      info.at("revision") != intent.at("expectedRevision") ||
      info.at("sha256") != intent.at("sha256") ||
      info.at("size") != intent.at("size") ||
      info.at("exists") != intent.at("exists") ||
      info.value("permissions", Json()) != intent.at("permissions") ||
      !info.at("upload").get<bool>())
    throw std::runtime_error("The owner returned another upload intent");
}
} // namespace
Json request_workspace_file(const WorkspaceFileExchange &exchange,
                            const std::string &operation, const Json &request,
                            std::size_t maximum) {
  if (!exchange || !maximum || maximum > 64ULL * 1024 * 1024 ||
      !is_workspace_file_operation(operation))
    throw std::invalid_argument(
        "A native file request needs an owner and bounded policy");
  if (operation != "file_save" && operation != "file_abandon")
    return hydrate(exchange, invoke(exchange, operation, request), maximum);
  const auto bytes = decode_binary_base64(
      request.at("contentBase64").get<std::string>(), maximum);
  if (bytes.size() <= workspace_control_file_bytes)
    return hydrate(exchange, invoke(exchange, operation, request), maximum);
  const auto intent = upload_metadata(request, bytes);
  if (operation == "file_abandon")
    return hydrate(exchange, invoke(exchange, "file_upload_abort", intent),
                   maximum);
  auto info = invoke(exchange, "file_upload_begin", intent).at("transfer");
  check_upload(info, intent);
  auto offset = number(info, "received", bytes.size());
  const auto chunk = number(info, "chunkBytes", workspace_control_file_bytes);
  if (!chunk)
    throw std::runtime_error("The owner returned a zero upload page size");
  if (info.at("closed").get<bool>())
    return hydrate(exchange,
                   invoke(exchange, "file_receipt",
                          {{"operationId", intent.at("operationId")}}),
                   maximum);
  while (offset < bytes.size()) {
    const auto count = std::min<std::uint64_t>(chunk, bytes.size() - offset);
    const auto part = std::string_view(bytes).substr(offset, count);
    info = invoke(exchange, "file_upload_part",
                  {{"operationId", intent.at("operationId")},
                   {"offset", offset},
                   {"contentBase64", encode_binary_base64(part)}})
               .at("transfer");
    check_upload(info, intent);
    if (info.at("closed").get<bool>() ||
        number(info, "received", bytes.size()) != offset + count)
      throw std::runtime_error(
          "The upload was closed or its acknowledged cursor differs");
    offset += count;
  }
  return hydrate(exchange,
                 invoke(exchange, "file_upload_commit",
                        {{"operationId", intent.at("operationId")}}),
                 maximum);
}
} // namespace naim::execution
