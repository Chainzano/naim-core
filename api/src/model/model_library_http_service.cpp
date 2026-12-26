#include "naim/api/model/model_library_http_service.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/control/model/model_entry_deletion.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/http/http_message_support.h"
#include "naim/operations/model_bundle_manifest.h"
#include "naim/platform/posix_file_descriptor.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

using nlohmann::json;

#if defined(__linux__)
namespace {

namespace fs = std::filesystem;
using naim::platform::PosixFileDescriptor;

fs::path ExportDirectory(const fs::path& path) {
  const auto normalized = path.lexically_normal();
  return normalized.filename().empty() ? normalized.parent_path() : normalized;
}

std::optional<fs::path> ModelExportRoot(const char* setting = "NAIM_MODEL_EXPORT_ROOT") {
  const char* configured_root = std::getenv(setting);
  if (configured_root == nullptr || *configured_root == '\0') {
    return std::nullopt;
  }
  std::error_code canonical_error;
  const fs::path root(ExportDirectory(configured_root));
  if (!root.is_absolute() || root == root.root_path() ||
      fs::canonical(root, canonical_error) != root || canonical_error) {
    return std::nullopt;
  }
  return root;
}

bool OpenExportModel(int directory, const fs::path& root, const json& model,
                     PosixFileDescriptor& output, std::uint64_t& size) {
  if (model.value("kind", std::string{}) != "file" ||
      model.value("format", std::string{}) != "gguf" || model.value("part_count", 0) != 1) {
    return false;
  }
  const fs::path listed_root(ExportDirectory(model.at("root").get<std::string>()));
  const fs::path path = model.at("path").get<std::string>();
  if (listed_root != root || path.parent_path() != root || path.extension() != ".gguf" ||
      !model.contains("paths") || model.at("paths") != json::array({path.string()})) {
    return false;
  }
  PosixFileDescriptor artifact(openat(
      directory, path.filename().c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  struct stat status {};
  if (artifact.Get() < 0 || fstat(artifact.Get(), &status) != 0 ||
      !S_ISREG(status.st_mode) || status.st_size < 4) {
    return false;
  }
  size = static_cast<std::uint64_t>(status.st_size);
  if (size != model.value("size_bytes", std::uint64_t{})) {
    return false;
  }
  std::array<char, 4> magic{};
  if (pread(artifact.Get(), magic.data(), magic.size(), 0) != 4 ||
      std::string_view(magic.data(), magic.size()) != "GGUF") {
    return false;
  }
  artifact.Swap(output);
  return true;
}

void MarkExportableModels(json& library) {
  const auto root = ModelExportRoot();
  if (!root) {
    return;
  }
  const PosixFileDescriptor directory(
      open(root->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (directory.Get() < 0) {
    return;
  }
  auto& models = library.at("items");
  std::map<std::string, std::size_t> counts;
  for (const auto& model : models) {
    ++counts[model.at("id").get<std::string>()];
  }
  for (auto& model : models) {
    std::uint64_t size{};
    PosixFileDescriptor artifact(-1);
    if (counts.at(model.at("id").get<std::string>()) == 1 &&
        OpenExportModel(directory.Get(), *root, model, artifact, size)) {
      model["compute_export"] = true;
    }
  }
}

std::optional<std::string> ReadArtifact(int fd, std::uint64_t offset, std::size_t size) {
  std::string bytes(size, '\0');
  std::size_t copied = 0;
  while (copied < size) {
    const auto count =
        pread(fd, bytes.data() + copied, size - copied, static_cast<off_t>(offset + copied));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return std::nullopt;
    }
    copied += static_cast<std::size_t>(count);
  }
  return bytes;
}

std::optional<std::uint64_t> ArtifactSize(int fd) {
  struct stat status {};
  if (fd < 0 || fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) {
    return std::nullopt;
  }
  return static_cast<std::uint64_t>(status.st_size);
}

struct BundleExport {
  std::string bytes;
  ModelBundleManifest manifest;
  std::string sha256;
};

std::optional<BundleExport> OpenBundleExport(int directory) {
  const PosixFileDescriptor manifest_fd(
      openat(directory, kModelBundleManifest, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  const auto size = ArtifactSize(manifest_fd.Get());
  if (!size || !*size || *size > kMaxBundleManifestBytes) {
    return std::nullopt;
  }
  auto bytes = ReadArtifact(manifest_fd.Get(), 0, static_cast<std::size_t>(*size));
  if (!bytes) {
    return std::nullopt;
  }
  auto manifest = ParseModelBundleManifest(*bytes);
  if (!manifest) {
    return std::nullopt;
  }
  auto digest = naim::ComputeSha256Hex(*bytes);
  return BundleExport{std::move(*bytes), std::move(*manifest), std::move(digest)};
}

std::optional<BundleExport> OpenListedBundle(int root_fd, const fs::path& root, const json& model) {
  const fs::path path = model.at("path").get<std::string>();
  if (model.value("kind", std::string{}) != "directory" ||
      model.value("format", std::string{}) != "model-directory" ||
      ExportDirectory(model.at("root").get<std::string>()) != root || path.parent_path() != root) {
    return std::nullopt;
  }
  const PosixFileDescriptor directory(
      openat(root_fd, path.filename().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (directory.Get() < 0) {
    return std::nullopt;
  }
  auto bundle = OpenBundleExport(directory.Get());
  if (!bundle) {
    return std::nullopt;
  }
  for (const auto& file : bundle->manifest.files) {
    const PosixFileDescriptor artifact(
        openat(directory.Get(), file.name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (ArtifactSize(artifact.Get()) != file.size_bytes) {
      return std::nullopt;
    }
    if (file.name == kModelBundleIndex) {
      const auto bytes = ReadArtifact(artifact.Get(), 0, static_cast<std::size_t>(file.size_bytes));
      if (!bytes || naim::ComputeSha256Hex(*bytes) != file.sha256 ||
          !IsValidModelBundleIndex(*bytes, bundle->manifest)) {
        return std::nullopt;
      }
    }
  }
  return bundle;
}

void MarkExportableBundles(json& library) {
  const auto root = ModelExportRoot("NAIM_MODEL_BUNDLE_EXPORT_ROOT");
  if (!root) {
    return;
  }
  const PosixFileDescriptor directory(
      open(root->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  if (directory.Get() < 0) {
    return;
  }
  std::map<std::string, std::size_t> ids;
  for (const auto& model : library.at("items")) {
    ++ids[model.at("id").get<std::string>()];
  }
  for (auto& model : library.at("items")) {
    if (ids.at(model.at("id").get<std::string>()) != 1) {
      continue;
    }
    if (const auto bundle = OpenListedBundle(directory.Get(), *root, model)) {
      model["compute_export"] = true;
      model["bundle_sha256"] = bundle->sha256;
      model["size_bytes"] = bundle->manifest.size_bytes;
      model["part_count"] = bundle->manifest.files.size();
    }
  }
}

bool IsDigest(std::string_view digest) {
  return digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == digest.npos;
}

std::optional<std::uint64_t> ParseUnsigned(std::string_view text) {
  std::uint64_t value{};
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

struct CloseDirectory {
  void operator()(DIR* value) const { closedir(value); }
};

}  // namespace
#endif

ModelLibraryHttpService::ModelLibraryHttpService(ModelLibraryHttpSupport support,
                                                 naim::controller::HuggingFaceHub hub)
    : support_(std::move(support)), hub_(std::move(hub)) {}

HttpResponse ModelLibraryHttpService::BuildResultResponse(
    const naim::controller::ServiceResult& result) const {
  return support_.build_json_response(
      naim::controller::ServiceOutcomeCode::Of(result.outcome), result.payload, {});
}

std::optional<std::string> ModelLibraryHttpService::JobId(const HttpRequest& request) {
  const json body = HttpMessageSupport::ParseJsonBody(request);
  if (body.contains("job_id") && body.at("job_id").is_string()) {
    const auto value = ModelLibraryService::Trim(body.at("job_id").get<std::string>());
    if (!value.empty()) {
      return value;
    }
  }
  if (const auto query =
          HttpMessageSupport::FindQueryString(request, "job_id");
      query.has_value()) {
    const auto value = ModelLibraryService::Trim(*query);
    if (!value.empty()) {
      return value;
    }
  }
  return std::nullopt;
}

std::optional<HttpResponse> ModelLibraryHttpService::HandleRequest(
    const std::string& db_path,
    const naim::controller::RoutedRequest& request) const {
  static const naim::controller::RouteActions<Action> actions{
      {"models.list", &ModelLibraryHttpService::List},
      {"models.export", &ModelLibraryHttpService::Export},
      {"models.bundle_manifest", &ModelLibraryHttpService::BundleManifest},
      {"models.bundle_chunk", &ModelLibraryHttpService::BundleChunk},
      {"models.update", &ModelLibraryHttpService::Update},
      {"models.delete", &ModelLibraryHttpService::Delete},
      {"models.huggingface.status", &ModelLibraryHttpService::HuggingFaceStatus},
      {"models.huggingface.save", &ModelLibraryHttpService::SaveHuggingFaceToken},
      {"models.inspect", &ModelLibraryHttpService::Inspect},
      {"models.download", &ModelLibraryHttpService::Download},
      {"models.quantize", &ModelLibraryHttpService::Quantize},
      {"models.deletion.status", &ModelLibraryHttpService::DeletionStatus},
      {"models.jobs", &ModelLibraryHttpService::Jobs},
      {"models.jobs.stop", &ModelLibraryHttpService::StopJob},
      {"models.jobs.resume", &ModelLibraryHttpService::ResumeJob},
      {"models.jobs.hide", &ModelLibraryHttpService::HideJob},
      {"models.jobs.delete", &ModelLibraryHttpService::DeleteJob},
  };
  const auto* action = actions.Find(request);
  if (action == nullptr) {
    return actions.HasPath(request)
               ? std::optional(support_.build_json_response(
                     405, json{{"status", "method_not_allowed"}}, {}))
               : std::nullopt;
  }
  try {
    return (this->**action)(db_path, request.http());
  } catch (const std::exception& error) {
    return HttpMessageSupport::BuildFailureResponse(request.http(), error);
  }
}

HttpResponse ModelLibraryHttpService::List(const std::string& db_path,
                                           const HttpRequest&) const {
  auto library = support_.model_library_service().BuildPayload(db_path);
#if defined(__linux__)
  MarkExportableModels(library);
  MarkExportableBundles(library);
#endif
  return support_.build_json_response(200, library, {});
}

HttpResponse ModelLibraryHttpService::Export(const std::string& db_path,
                                             const HttpRequest& request) const {
  const auto error = [&](int status, const char* message) {
    return support_.build_json_response(status, json{{"message", message}}, {});
  };
#if defined(__linux__)
  constexpr std::size_t kChunkBytes = 1024U * 1024U;
  const auto root = ModelExportRoot();
  if (!root) {
    return error(404, "Model export directory is unavailable.");
  }

  const auto model_id = HttpMessageSupport::FindQueryString(request, "model_id").value_or("");
  const auto offset_text = HttpMessageSupport::FindQueryString(request, "offset").value_or("");
  std::uint64_t offset{};
  const auto end = offset_text.data() + offset_text.size();
  const auto parsed = std::from_chars(offset_text.data(), end, offset);
  if (!model_id.starts_with("model-") || model_id.size() != 70 ||
      model_id.find_first_not_of("0123456789abcdef", 6) != std::string::npos ||
      parsed.ec != std::errc{} || parsed.ptr != end) {
    return error(400, "Specify a model ID and a decimal byte offset.");
  }

  const auto library = support_.model_library_service().BuildPayload(db_path);
  const json* model = nullptr;
  for (const auto& item : library.at("items")) {
    if (item.value("id", std::string{}) == model_id) {
      if (model != nullptr) {
        return error(409, "Model export matches more than one artifact.");
      }
      model = &item;
    }
  }
  const PosixFileDescriptor directory(
      open(root->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
  PosixFileDescriptor artifact(-1);
  std::uint64_t size{};
  if (model == nullptr || directory.Get() < 0 ||
      !OpenExportModel(directory.Get(), *root, *model, artifact, size)) {
    return error(404, "A single-file GGUF model is unavailable for export.");
  }
  if (offset > size) {
    return error(416, "Model export offset is beyond the end of the file.");
  }

  std::vector<unsigned char> data(static_cast<std::size_t>(std::min<std::uint64_t>(
      size - offset, kChunkBytes)));
  std::size_t bytes_read = 0;
  while (bytes_read < data.size()) {
    const auto count = pread(artifact.Get(), data.data() + bytes_read, data.size() - bytes_read,
                             static_cast<off_t>(offset + bytes_read));
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      return error(409, "Model changed during export.");
    }
    bytes_read += static_cast<std::size_t>(count);
  }
  return support_.build_json_response(
      200,
      json{{"model_id", model_id}, {"offset", offset}, {"size_bytes", size},
           {"data_base64", naim::EncodeBytesBase64(data)}},
      {{"Cache-Control", "no-store"}});
#else
  static_cast<void>(db_path);
  static_cast<void>(request);
  return error(404, "Model export requires Linux.");
#endif
}

HttpResponse ModelLibraryHttpService::BundleManifest(const std::string& db_path,
                                                     const HttpRequest& request) const {
#if defined(__linux__)
  const auto model_id = HttpMessageSupport::FindQueryString(request, "model_id").value_or("");
  if (!model_id.starts_with("model-") || !IsDigest(std::string_view(model_id).substr(6))) {
    return support_.build_json_response(400, json{{"message", "Specify a valid model ID."}}, {});
  }
  const auto root = ModelExportRoot("NAIM_MODEL_BUNDLE_EXPORT_ROOT");
  if (root) {
    const PosixFileDescriptor directory(
        open(root->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.Get() >= 0) {
      const auto library = support_.model_library_service().BuildPayload(db_path);
      const json* selected = nullptr;
      for (const auto& model : library.at("items")) {
        if (model.at("id") != model_id) {
          continue;
        }
        if (selected) {
          return support_.build_json_response(409, json{{"message", "Model ID is ambiguous."}}, {});
        }
        selected = &model;
      }
      if (selected) {
        if (auto bundle = OpenListedBundle(directory.Get(), *root, *selected)) {
          return {.status_code = 200,
                  .content_type = "application/json",
                  .body = std::move(bundle->bytes),
                  .headers = {{"Cache-Control", "no-store"}}};
        }
      }
    }
  }
#else
  static_cast<void>(db_path);
  static_cast<void>(request);
#endif
  return support_.build_json_response(404, json{{"message", "Model bundle export is unavailable."}},
                                      {});
}

HttpResponse ModelLibraryHttpService::BundleChunk(const std::string&,
                                                  const HttpRequest& request) const {
  const auto error = [&](int status, const char* message) {
    return support_.build_json_response(status, json{{"message", message}}, {});
  };
#if defined(__linux__)
  const auto digest = HttpMessageSupport::FindQueryString(request, "sha256").value_or("");
  const auto index =
      ParseUnsigned(HttpMessageSupport::FindQueryString(request, "file").value_or(""));
  const auto offset =
      ParseUnsigned(HttpMessageSupport::FindQueryString(request, "offset").value_or(""));
  if (!IsDigest(digest) || !index || !offset) {
    return error(400, "Specify a bundle digest, file index and byte offset.");
  }
  const auto root = ModelExportRoot("NAIM_MODEL_BUNDLE_EXPORT_ROOT");
  if (!root) {
    return error(404, "Model bundle export is unavailable.");
  }
  const int fd = open(root->c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return error(404, "Model bundle export is unavailable.");
  }
  const std::unique_ptr<DIR, CloseDirectory> listing(fdopendir(fd));
  if (!listing) {
    close(fd);
    return error(404, "Model bundle export is unavailable.");
  }
  // Restrict content reads to prepared directories in the approved export root.
  // Chunks do not scan the full library or write to the controller database.
  while (const auto* entry = readdir(listing.get())) {
    if (entry->d_name[0] == '.') {
      continue;
    }
    const PosixFileDescriptor directory(
        openat(fd, entry->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (directory.Get() < 0) {
      continue;
    }
    const auto bundle = OpenBundleExport(directory.Get());
    if (!bundle || bundle->sha256 != digest) {
      continue;
    }
    if (*index >= bundle->manifest.files.size()) {
      return error(404, "Model bundle file is unavailable.");
    }
    const auto& file = bundle->manifest.files[static_cast<std::size_t>(*index)];
    if (*offset > file.size_bytes) {
      return error(416, "Model export offset is beyond the end of the file.");
    }
    const PosixFileDescriptor artifact(
        openat(directory.Get(), file.name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    if (ArtifactSize(artifact.Get()) != file.size_bytes) {
      return error(409, "Model bundle file changed.");
    }
    const auto size = static_cast<std::size_t>(
        std::min<std::uint64_t>(file.size_bytes - *offset, kModelBundleChunkBytes));
    if (auto bytes = ReadArtifact(artifact.Get(), *offset, size)) {
      return {.status_code = 200,
              .content_type = "application/octet-stream",
              .body = std::move(*bytes),
              .headers = {{"Cache-Control", "no-store"}}};
    }
    return error(409, "Model bundle file changed.");
  }
#else
  static_cast<void>(request);
#endif
  return error(404, "Model bundle export is unavailable.");
}

HttpResponse ModelLibraryHttpService::Update(const std::string& db_path,
                                             const HttpRequest& request) const {
  json body;
  try {
    body = HttpMessageSupport::ParseJsonBody(request);
  } catch (const std::exception& error) {
    return support_.build_json_response(422, json{{"message", error.what()}}, {});
  }
  return BuildResultResponse(support_.model_library_service().UpdateMetadata(db_path, body));
}

HttpResponse ModelLibraryHttpService::Delete(const std::string& db_path,
                                             const HttpRequest& request) const {
  const json body = HttpMessageSupport::ParseJsonBody(request);
  std::string model_id;
  if (HttpMessageSupport::FindQueryString(request, "model_id")) {
    return support_.build_json_response(
        400, json{{"status", "bad_request"}, {"message", "model_id must be in the body"}}, {});
  }
  if (body.contains("model_id")) {
    // An empty id must not become a deletion by path: it can name another model.
    if (body.at("model_id").is_string()) {
      model_id = body.at("model_id").get<std::string>();
    }
    if (model_id.empty() || (body.contains("path") && !body.at("path").is_string())) {
      return support_.build_json_response(
          400,
          json{{"status", "bad_request"},
               {"message", "model_id must be a string with text, and path must be a string"}},
          {});
    }
  }
  const auto path = body.contains("path") && body.at("path").is_string()
                        ? body.at("path").get<std::string>()
                        : HttpMessageSupport::FindQueryString(request, "path").value_or("");
  return BuildResultResponse(
      naim::controller::ModelEntryDeletion(support_.model_library_service(), db_path)
          .Delete(naim::controller::AuthRequestCredentials::From(request), model_id, path));
}

HttpResponse ModelLibraryHttpService::DeletionStatus(const std::string& db_path,
                                                     const HttpRequest& request) const {
  naim::ControllerStore store(db_path);
  const auto caller = naim::controller::AuthRequestCredentials::From(request);
  const auto user =
      AuthSupportService().AuthenticateControllerUserSession(store, caller);
  if (!user.has_value()) {
    // A deletion belongs to a person. A service account has none.
    return support_.build_json_response(
        404, json{{"message", "Cleanup plan not found."}}, {});
  }
  std::string plan_id;
  std::string run_id;
  try {
    const json body = HttpMessageSupport::ParseJsonBody(request);
    plan_id = body.at("plan_id").get<std::string>();
    run_id = body.at("run_id").get<std::string>();
  } catch (const json::exception&) {
    return support_.build_json_response(
        422, json{{"message", "The body needs the fields plan_id and run_id."}}, {});
  }
  try {
    return support_.build_json_response(
        200,
        naim::controller::TrainingArtifactCleanup(store).ReadOwned(
            plan_id, run_id, user->first.id,
            caller.mcp_identity ? caller.mcp_identity->key_id : std::string{}),
        {});
  } catch (const std::out_of_range& error) {
    return support_.build_json_response(404, json{{"message", error.what()}}, {});
  } catch (const std::invalid_argument& error) {
    // The report of a node does not agree with the plan.
    return support_.build_json_response(422, json{{"message", error.what()}}, {});
  }
}

HttpResponse ModelLibraryHttpService::HuggingFaceStatus(const std::string&,
                                                        const HttpRequest&) const {
  try {
    return support_.build_json_response(
        200, support_.model_library_service().BuildHuggingFaceAuthPayload(), {});
  } catch (const std::exception&) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", "Hugging Face authentication is unavailable"}},
        {});
  }
}

HttpResponse ModelLibraryHttpService::SaveHuggingFaceToken(const std::string&,
                                                           const HttpRequest& request) const {
  const json body = HttpMessageSupport::ParseJsonBody(request);
  try {
    return BuildResultResponse(support_.model_library_service().SetHuggingFaceAuth(body));
  } catch (const std::exception&) {
    return support_.build_json_response(
        500,
        json{{"status", "internal_error"},
             {"message", "Hugging Face authentication is unavailable"}},
        {});
  }
}

HttpResponse ModelLibraryHttpService::Inspect(const std::string&,
                                              const HttpRequest& request) const {
  return BuildResultResponse(hub_.Inspect(HttpMessageSupport::ParseJsonBody(request)));
}

HttpResponse ModelLibraryHttpService::Download(const std::string& db_path,
                                               const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().EnqueueDownload(
          db_path, HttpMessageSupport::ParseJsonBody(request)));
}

HttpResponse ModelLibraryHttpService::Quantize(const std::string& db_path,
                                               const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().EnqueueQuantization(
          db_path, HttpMessageSupport::ParseJsonBody(request)));
}

HttpResponse ModelLibraryHttpService::Jobs(const std::string& db_path,
                                           const HttpRequest&) const {
  return support_.build_json_response(
      200, support_.model_library_service().BuildJobsPayload(db_path), {});
}

HttpResponse ModelLibraryHttpService::StopJob(const std::string& db_path,
                                              const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().StopDownloadJob(db_path, JobId(request)));
}

HttpResponse ModelLibraryHttpService::ResumeJob(const std::string& db_path,
                                                const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().ResumeDownloadJob(db_path, JobId(request)));
}

HttpResponse ModelLibraryHttpService::HideJob(const std::string& db_path,
                                              const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().HideDownloadJob(db_path, JobId(request)));
}

HttpResponse ModelLibraryHttpService::DeleteJob(const std::string& db_path,
                                                const HttpRequest& request) const {
  return BuildResultResponse(
      support_.model_library_service().DeleteDownloadJob(db_path, JobId(request)));
}

}  // namespace naim::controller
