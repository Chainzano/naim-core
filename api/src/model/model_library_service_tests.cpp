#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#include "naim/api/model/model_library_http_service.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/model/model_library_service.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/runtime/model_download_staging.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::ModelLibraryHttpService;
using naim::controller::ModelLibraryHttpSupport;
using naim::controller::ModelLibraryService;
using naim::controller::ModelLibrarySupport;

namespace fs = std::filesystem;

namespace {

// Runs a request through the API handler of the model library, as the
// controller does.
HttpResponse CallHttp(const ModelLibraryService& service, const std::string& db_path,
                      const HttpRequest& request) {
  const auto response =
      ModelLibraryHttpService(ModelLibraryHttpSupport(service))
          .HandleRequest(db_path, naim::controller::RoutedRequest(request));
  if (!response.has_value()) {
    throw std::runtime_error("the model library API has no route for " + request.path);
  }
  return *response;
}

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string ReadFile(const fs::path& path) {
  std::ifstream input(path);
  std::string contents;
  std::getline(input, contents);
  return contents;
}

std::string FileUrlForPath(const fs::path& path) {
  return "file://" + fs::absolute(path).string();
}

void WriteExecutableScript(const fs::path& path, const std::string& body) {
  {
    std::ofstream out(path);
    out << body;
  }
  fs::permissions(
      path,
      fs::perms::owner_exec | fs::perms::owner_read | fs::perms::owner_write,
      fs::perm_options::replace);
}

naim::ModelLibraryDownloadJobRecord WaitForJobStatus(
    naim::ControllerStore& store,
    const std::string& job_id,
    const std::string& expected_status) {
  for (int attempt = 0; attempt < 80; ++attempt) {
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    auto job = store.LoadModelLibraryDownloadJob(job_id);
    Expect(job.has_value(), "job should remain persisted while waiting");
    if (job->status == expected_status) {
      return *job;
    }
  }
  throw std::runtime_error("timed out waiting for model library job status " + expected_status);
}

HttpRequest JsonRequest(
    const std::string& method,
    const std::string& path,
    const nlohmann::json& body) {
  HttpRequest request;
  request.method = method;
  request.path = path;
  request.body = body.dump();
  request.headers["Content-Type"] = "application/json";
  return request;
}

void UpsertHost(
    naim::ControllerStore& store,
    const std::string& node_name,
    const std::string& derived_role,
    const fs::path& storage_root,
    std::uint64_t free_bytes) {
  naim::RegisteredHostRecord host;
  host.node_name = node_name;
  host.registration_state = "registered";
  host.session_state = "connected";
  host.execution_mode = "mixed";
  host.derived_role = derived_role;
  host.role_reason = "test";
  host.session_expires_at =
      naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.last_heartbeat_at =
      naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
  host.capabilities_json =
      nlohmann::json{
          {"storage_root", storage_root.string()},
          {"storage_total_bytes", 500ULL * 1024ULL * 1024ULL * 1024ULL},
          {"storage_free_bytes", free_bytes},
      }
          .dump();
  host.created_at = "2026-03-30 00:00:00";
  host.updated_at = host.created_at;
  store.UpsertRegisteredHost(host);
}

}  // namespace

namespace {
void CheckRetainedAndReportedTrainingModels() {
  const auto root =
      fs::temp_directory_path() /
      ("naim-retained-model-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root);
  struct Scope {
    fs::path path;
    ~Scope() {
      std::error_code error;
      fs::remove_all(path, error);
    }
  } scope{root};
  const auto db_path = (root / "controller.sqlite").string();
  naim::ControllerStore store(db_path);
  store.Initialize();
  naim::controller::TrainingArtifacts artifacts(store);
  const std::string sha(64, 'a');
  const nlohmann::json metadata{
      {"artifact_contract_version", 2},          {"kind", "model"},
      {"format", "gemma-audio-reader-v1"},       {"sha256", sha},
      {"dependencies", nlohmann::json::array()}, {"size_bytes", 1234}};
  const nlohmann::json replica{
      {"node_name", "store01"},
      {"path", "/retained/reader"},
      {"path_kind", "directory"},
      {"manifest_path", "/retained/manifest.json"},
      {"manifest_sha256", std::string(64, 'b')},
      {"storage_publication",
       {{"node_name", "store01"}, {"status", "verified"}}}};
  sqlite3 *raw = nullptr;
  Expect(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK,
         "retained model fixture database should open");
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
  naim::SqliteStatement version(
      raw, "INSERT INTO training_artifact_versions VALUES(?1,'English',?2,1)");
  version.BindText(1, sha);
  version.BindText(2, metadata.dump());
  version.StepDone();
  naim::SqliteStatement copy(raw, "INSERT INTO training_artifact_replicas "
                                  "VALUES('copy',?1,'store01',?2,1,'ready')");
  copy.BindText(1, sha);
  copy.BindText(2, replica.dump());
  copy.StepDone();
  auto retained = metadata;
  retained.update(replica);
  retained["model_path"] = replica.at("path");
  retained["artifact_type"] = "asr";
  retained["library_name"] = "Checked English model";
  retained["quantization"] = "none";
  retained["acceptance"] = {{"status", "experimental"},
                            {"automatic_selection_eligible", false}};
  store.UpsertControllerSetting("model_library.retained_models",
                                nlohmann::json::array({retained}).dump());
  naim::controller::ControllerRequestSupport support;
  ModelLibraryService service{ModelLibrarySupport(support), {}, {}};
  const auto payload = service.BuildPayload(db_path);
  const auto &items = payload.at("items");
  const auto found =
      std::find_if(items.begin(), items.end(), [&](const auto &item) {
        return item.value("sha256", std::string{}) == sha;
      });
  Expect(found != items.end() && found->at("copy_available") &&
             found->at("node_name") == "store01" &&
             found->at("size_bytes") == 1234 &&
             found->at("model_status") == "experimental" &&
             !found->contains("source_run_id"),
         "a retained model must remain available without a deleted run link");
  Expect(store.LoadModelTrainingRuns().empty(),
         "retaining a model must not restore old Training history");

  auto registered = retained;
  registered.erase("quantization");
  registered["library_run_id"] = "reported-run";
  nlohmann::json report{
      {"kind", "report"},
      {"format", "naim-model-report-v1"},
      {"complete", true},
      {"model", {{"sha256", std::string(64, 'c')}}},
      {"package", {{"quantization", "none"}, {"size_bytes", 1234}}}};
  nlohmann::json run{
      {"id", "reported-run"},
      {"graph", nlohmann::json::object()},
      {"stages", nlohmann::json::array({{{"result", registered}},
                                         {{"result", report}}})}};
  store.UpsertControllerSetting("model_library.retained_models", "[]");
  const auto quantization = [&] {
    store.UpsertModelTrainingRun({"reported-run", run.dump()});
    const auto current = service.BuildPayload(db_path);
    const auto& models = current.at("items");
    const auto model = std::find_if(
        models.begin(), models.end(), [&](const auto& item) {
          return item.value("sha256", std::string{}) == sha;
        });
    Expect(model != models.end(), "the registered model must remain visible");
    return model->at("quantization").get<std::string>();
  };
  Expect(quantization().empty(),
         "a report for other weights must not supply model quantization");
  run["stages"][1]["result"]["model"].erase("sha256");
  Expect(quantization().empty(),
         "a report without a weight identity must not supply quantization");
  run["stages"][1]["result"]["model"]["sha256"] = sha;
  Expect(quantization() == "none",
         "the exact model report must supply measured quantization");
  run["stages"][1]["result"]["package"]["quantization"] = nullptr;
  Expect(quantization().empty(),
         "unmeasured quantization must remain unknown");
  run["stages"][1]["result"]["package"]["quantization"] = "none";
  run["stages"][0]["result"]["quantization"] = "Q8_0";
  Expect(quantization() == "Q8_0",
         "a report must not replace explicit artifact quantization");
}
// A database from an earlier release has no transport column. The store adds
// it, and the jobs of that database keep the Hugging Face client.
void CheckDownloadTransportMigration() {
  const auto root =
      fs::temp_directory_path() /
      ("naim-download-transport-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(root);
  struct Scope {
    fs::path path;
    ~Scope() {
      std::error_code error;
      fs::remove_all(path, error);
    }
  } scope{root};
  const auto db_path = (root / "controller.sqlite").string();
  {
    sqlite3* raw = nullptr;
    Expect(sqlite3_open(db_path.c_str(), &raw) == SQLITE_OK,
           "the old database should open");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    Expect(sqlite3_exec(raw,
                        "CREATE TABLE model_library_download_jobs ("
                        "id TEXT PRIMARY KEY, status TEXT NOT NULL DEFAULT 'queued', "
                        "model_id TEXT NOT NULL DEFAULT '', target_root TEXT NOT NULL DEFAULT '', "
                        "target_subdir TEXT NOT NULL DEFAULT '', "
                        "source_urls_json TEXT NOT NULL DEFAULT '[]', "
                        "target_paths_json TEXT NOT NULL DEFAULT '[]', "
                        "current_item TEXT NOT NULL DEFAULT '', bytes_total INTEGER, "
                        "bytes_done INTEGER NOT NULL DEFAULT 0, "
                        "part_count INTEGER NOT NULL DEFAULT 0, "
                        "error_message TEXT NOT NULL DEFAULT '', "
                        "created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP, "
                        "updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP);"
                        "INSERT INTO model_library_download_jobs(id) VALUES('mdl-old');",
                        nullptr, nullptr, nullptr) == SQLITE_OK,
           "the old database should get a job without transport");
  }
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto job = store.LoadModelLibraryDownloadJob("mdl-old");
  Expect(job.has_value() && job->transport == "xet",
         "an old job did not get the Hugging Face client transport");
  job->transport = "http";
  store.UpsertModelLibraryDownloadJob(*job);
  Expect(store.LoadModelLibraryDownloadJob("mdl-old")->transport == "http",
         "the store did not keep the http transport");
}
#if defined(__linux__)
void CheckModelExport(const fs::path& test_root) {
  constexpr std::size_t kChunkBytes = 1024U * 1024U;
  const auto root = fs::canonical(test_root) / "export";
  const auto db_path = (test_root / "export.sqlite").string();
  fs::create_directories(root / "nested");
  const auto valid = root / "valid.gguf";
  const auto nested = root / "nested" / "nested.gguf";
  const auto link = root / "link.gguf";
  const std::string contents = "GGUF" + std::string(kChunkBytes, 'x');
  std::ofstream(valid, std::ios::binary) << contents;
  std::ofstream(nested, std::ios::binary) << contents;
  fs::create_symlink(nested, link);

  const char* configured = std::getenv("NAIM_MODEL_EXPORT_ROOT");
  struct RestoreExportRoot {
    std::optional<std::string> value;
    ~RestoreExportRoot() {
      if (value) {
        setenv("NAIM_MODEL_EXPORT_ROOT", value->c_str(), 1);
      } else {
        unsetenv("NAIM_MODEL_EXPORT_ROOT");
      }
    }
  } restore{configured ? std::optional<std::string>(configured) : std::nullopt};
  unsetenv("NAIM_MODEL_EXPORT_ROOT");

  naim::controller::ControllerRequestSupport support;
  naim::controller::ModelToolSettings models;
  models.library_roots = {root.string()};
  ModelLibraryService service{ModelLibrarySupport(support), std::move(models), {}};
  const auto list = [&] {
    return nlohmann::json::parse(
        CallHttp(service, db_path, JsonRequest("GET", "/api/v1/model-library", {})).body)
        .at("items");
  };
  const auto export_model = [&](const std::string& id, const std::string& offset) {
    auto request = JsonRequest("GET", "/api/v1/model-library/export", {});
    request.query_params = {{"model_id", id}, {"offset", offset}};
    return CallHttp(service, db_path, request);
  };

  std::string id;
  for (const auto& model : list()) {
    Expect(!model.contains("compute_export"), "exports require explicit enablement");
    if (model.at("path") == valid.string()) {
      id = model.at("id").get<std::string>();
    }
  }
  Expect(!id.empty() && export_model(id, "0").status_code == 404,
         "a disabled export must refuse a registered model");
  setenv("NAIM_MODEL_EXPORT_ROOT", root.c_str(), 1);
  for (const auto& model : list()) {
    const bool exported = model.at("path") == valid.string();
    Expect(model.value("compute_export", false) == exported,
           "only direct regular GGUF files can be exported");
    if (!exported) {
      Expect(export_model(model.at("id").get<std::string>(), "0").status_code == 404,
             "nested or linked models must be refused");
    }
  }

  const auto check_chunk = [&](std::size_t offset, std::size_t expected) {
    const auto response = export_model(id, std::to_string(offset));
    Expect(response.status_code == 200, "an enabled model must export");
    const auto body = nlohmann::json::parse(response.body);
    const auto bytes = naim::DecodeBytesBase64(body.at("data_base64").get<std::string>());
    Expect(body.at("offset") == offset && body.at("model_id") == id &&
               body.at("size_bytes") == contents.size() && bytes.size() == expected &&
               std::equal(bytes.begin(), bytes.end(), contents.begin() + offset),
           "model export bytes and offsets must match the source");
  };
  check_chunk(0, kChunkBytes);
  check_chunk(kChunkBytes, 4);
  check_chunk(contents.size(), 0);
  Expect(export_model(id, "-1").status_code == 400 &&
             export_model(id, std::to_string(contents.size() + 1U)).status_code == 416 &&
             export_model("../valid.gguf", "0").status_code == 400,
         "model export must refuse an invalid identifier or offset");
}

void CheckModelBundleExport(const fs::path& test_root) {
  const auto root = fs::canonical(test_root) / "bundle-root";
  const auto model = root / "example";
  const auto db_path = (test_root / "bundle.sqlite").string();
  fs::create_directories(model);
  const std::string data = std::string(8 * 1024 * 1024, 'x') + std::string("\0y", 2);
  const std::map<std::string, std::string> files{
      {"config.json", "{}"},
      {"model-00001.safetensors", data},
      {"model-00002.safetensors", "second"},
      {"model.safetensors.index.json",
       R"({"weight_map":{"a":"model-00001.safetensors","b":"model-00002.safetensors"}})"}};
  auto records = nlohmann::json::array();
  std::uint64_t total = 0;
  for (const auto& [name, bytes] : files) {
    std::ofstream(model / name, std::ios::binary) << bytes;
    records.push_back(
        {{"name", name}, {"sha256", naim::ComputeSha256Hex(bytes)}, {"size_bytes", bytes.size()}});
    total += bytes.size();
  }
  const auto manifest = nlohmann::json{{"files", records}, {"version", 1}}.dump();
  const auto sha256 = naim::ComputeSha256Hex(manifest);
  std::ofstream(model / ".naim-bundle.json", std::ios::binary) << manifest;

  constexpr char setting[] = "NAIM_MODEL_BUNDLE_EXPORT_ROOT";
  const char* configured = std::getenv(setting);
  struct Restore {
    std::optional<std::string> previous;
    ~Restore() {
      if (previous) {
        setenv("NAIM_MODEL_BUNDLE_EXPORT_ROOT", previous->c_str(), 1);
      } else {
        unsetenv("NAIM_MODEL_BUNDLE_EXPORT_ROOT");
      }
    }
  } restore{configured ? std::optional<std::string>(configured) : std::nullopt};
  setenv(setting, root.c_str(), 1);
  naim::controller::ControllerRequestSupport support;
  naim::controller::ModelToolSettings models;
  models.library_roots = {root.string()};
  ModelLibraryService service{ModelLibrarySupport(support), std::move(models), {}};
  const auto list = [&] {
    return nlohmann::json::parse(
               CallHttp(service, db_path, JsonRequest("GET", "/api/v1/model-library", {})).body)
        .at("items")
        .at(0);
  };
  const auto row = list();
  Expect(row.value("compute_export", false) && row.at("part_count") == files.size() &&
             row.at("size_bytes") == total && row.at("bundle_sha256") == sha256,
         "valid bundle not marked for export");
  auto request = JsonRequest("GET", "/api/v1/model-library/bundle-manifest", {});
  request.query_params = {{"model_id", row.at("id").get<std::string>()}};
  const auto result = CallHttp(service, db_path, request);
  Expect(result.status_code == 200 && result.body == manifest, "manifest bytes changed in transit");

  const auto chunk = [&](std::string index, std::size_t offset) {
    auto part = JsonRequest("GET", "/api/v1/model-library/bundle-chunk", {});
    part.query_params = {{"sha256", sha256}, {"file", index}, {"offset", std::to_string(offset)}};
    return CallHttp(service, db_path, part);
  };
  const auto first = chunk("1", 0);
  Expect(first.status_code == 200 && first.content_type == "application/octet-stream" &&
             first.body == data.substr(0, 8 * 1024 * 1024),
         "bundle chunk is incorrect");
  const auto last = chunk("1", first.body.size());
  Expect(last.status_code == 200 && last.body == data.substr(first.body.size()),
         "binary bytes were lost");
  Expect(chunk("../config.json", 0).status_code == 400 && chunk("7", 0).status_code == 404 &&
             chunk("1", data.size() + 1).status_code == 416,
         "bad bundle arguments were accepted");

  const auto original = model / "model-00001.safetensors";
  const auto renamed = test_root / "outside.safetensors";
  fs::rename(original, renamed);
  fs::create_symlink(renamed, original);
  Expect(chunk("1", 0).status_code == 409 && !list().value("compute_export", false),
         "symbolic link escaped the bundle root");
  fs::remove(original);
  fs::rename(renamed, original);

  const std::string unsafe = R"({"weight_map":{"a":"../outside.safetensors"}})";
  std::ofstream(model / "model.safetensors.index.json") << unsafe;
  records.back()["sha256"] = naim::ComputeSha256Hex(unsafe);
  records.back()["size_bytes"] = unsafe.size();
  std::ofstream(model / ".naim-bundle.json")
      << nlohmann::json{{"files", records}, {"version", 1}}.dump();
  Expect(!list().value("compute_export", false), "bundle index accepted a path outside the model");
}
#endif

} // namespace

int model_library_service_tests() {
  Expect(naim::ModelDownloadRootAllowed("/models/a", "/other;/models") &&
         !naim::ModelDownloadRootAllowed("/models/../outside", "/models") &&
         !naim::ModelDownloadRootAllowed("/models2", "/models") &&
         !naim::ModelDownloadRootAllowed("/models", "/"), "restrict model roots");
  const auto origins = "https://models.test;http://local:8000";
  Expect(naim::ModelDownloadSourceAllowed("http://local:8000/file", origins) &&
         !naim::ModelDownloadSourceAllowed("https://models.test@other/file", origins) &&
         !naim::ModelDownloadSourceAllowed("https://models.test.other/file", origins) &&
         !naim::ModelDownloadSourceAllowed("file:///data/model", origins) &&
         !naim::ModelDownloadSourceAllowed("ftp://models.test/file", "") &&
         !naim::ModelDownloadSourceAllowed("--config", ""), "restrict model sources");
  CheckRetainedAndReportedTrainingModels();
  CheckDownloadTransportMigration();
  const fs::path temp_root =
      fs::temp_directory_path() /
      ("naim-model-library-tests-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  const fs::path db_path = temp_root / "controller.sqlite";
  const fs::path src_root = temp_root / "src";
  const fs::path dst_root = temp_root / "dst";
  const fs::path storage_root = temp_root / "storage-dst";
  const fs::path source_path = src_root / "smoke.gguf";
  const fs::path target_path = dst_root / "smoke.gguf";
  std::error_code error;
  fs::remove_all(temp_root, error);
  fs::create_directories(src_root);
  fs::create_directories(dst_root);
  fs::create_directories(storage_root);
#if defined(__linux__)
  CheckModelExport(temp_root);
  CheckModelBundleExport(temp_root);
#endif
  {
    std::ofstream out(source_path);
    out << "persistent-model-library-job";
  }
            const auto source_payload_size = fs::file_size(source_path);
	    const fs::path tools_root = temp_root / "tools";
    fs::create_directories(tools_root);
    const fs::path fake_convert = tools_root / "fake-convert.sh";
    const fs::path fake_quantize = tools_root / "fake-quantize.sh";
    const fs::path fake_quantize_fail = tools_root / "fake-quantize-fail.sh";
    const fs::path fake_vllm_fp8_calibrator = tools_root / "fake-vllm-fp8-calibrator.sh";
    const fs::path fake_hugging_face_client = tools_root / "hf";
    const fs::path fake_hugging_face_log = tools_root / "hf-arguments.txt";
    WriteExecutableScript(
        fake_convert,
        "#!/bin/sh\n"
        "out=\"\"\n"
        "model=\"\"\n"
        "while [ $# -gt 0 ]; do\n"
        "  if [ \"$1\" = \"--outfile\" ]; then out=\"$2\"; shift 2; continue; fi\n"
        "  model=\"$1\"\n"
        "  shift\n"
        "done\n"
        "input=$(find \"$model\" -name '*.safetensors' | sort | head -n 1)\n"
        "mkdir -p \"$(dirname \"$out\")\"\n"
        "printf 'GGUF:' > \"$out\"\n"
        "cat \"$input\" >> \"$out\"\n");
    WriteExecutableScript(
        fake_quantize,
        "#!/bin/sh\n"
        "input=\"$1\"\n"
        "output=\"$2\"\n"
        "quant=\"$3\"\n"
        "mkdir -p \"$(dirname \"$output\")\"\n"
        "printf '%s:' \"$quant\" > \"$output\"\n"
        "cat \"$input\" >> \"$output\"\n");
    WriteExecutableScript(
        fake_quantize_fail,
        "#!/bin/sh\n"
        "exit 17\n");
    WriteExecutableScript(
        fake_vllm_fp8_calibrator,
        "#!/bin/sh\n"
        "model=\"\"\n"
        "out=\"\"\n"
        "while [ $# -gt 0 ]; do\n"
        "  case \"$1\" in\n"
        "    --model) model=\"$2\"; shift 2 ;;\n"
        "    --output-dir) out=\"$2\"; shift 2 ;;\n"
        "    *) shift ;;\n"
        "  esac\n"
        "done\n"
        "test -n \"$model\"\n"
        "test -n \"$out\"\n"
        "mkdir -p \"$out\"\n"
        "printf 'fp8-scales:%s' \"$model\" > \"$out/model.safetensors\"\n"
        "printf '{\"artifact\":\"%s/model.safetensors\"}\\n' \"$out\" > \"$out/manifest.json\"\n");
    WriteExecutableScript(
        fake_hugging_face_client,
        "#!/bin/sh\n"
        "set -eu\n"
        "if [ \"$1\" = models ]; then\n"
        "  printf '%s\\n' '[{\"path\":\"config.json\",\"size\":2},{\"path\":\"nested/model.safetensors\",\"size\":3},"
        "{\"path\":\"hf_quant_config.json\",\"size\":2},{\"path\":\"tiktoken/tokenizer.model\",\"size\":2},"
        "{\"path\":\"README.md\",\"size\":2},{\"path\":\"edit.pt\",\"size\":2}]'\n"
        "  exit 0\n"
        "fi\n"
        "test \"$1\" = download\n"
        "repo_id=$2\n"
        "relative_path=$3\n"
        "shift 3\n"
        "local_dir=\n"
        "while [ \"$#\" -gt 0 ]; do\n"
        "  if [ \"$1\" = --local-dir ]; then local_dir=$2; shift 2; else shift; fi\n"
        "done\n"
        "mkdir -p \"$local_dir/$(dirname -- \"$relative_path\")\"\n"
        "printf xet-model > \"$local_dir/$relative_path\"\n"
        "printf '%s\\n%s\\n' \"$repo_id\" \"$relative_path\" > \"$NAIM_HF_TEST_LOG\"\n");
    const naim::controller::ModelToolSettings tools{
        .python = "/bin/sh",
        .convert_script = fake_convert.string(),
        .quantize = fake_quantize.string(),
        .vllm_fp8_calibrator = fake_vllm_fp8_calibrator.string()};
    const naim::HuggingFaceSettings hugging_face{.cli = fake_hugging_face_client.string()};
    setenv("NAIM_HF_TEST_LOG", fake_hugging_face_log.string().c_str(), 1);

    naim::ControllerStore store(db_path.string());
    store.Initialize();
    UpsertHost(
        store,
        "worker-node-a",
        "compute",
        dst_root,
        500ULL * 1024ULL * 1024ULL * 1024ULL);
    UpsertHost(
        store,
        "storage-node-a",
        "storage",
        storage_root,
        500ULL * 1024ULL * 1024ULL * 1024ULL);
    UpsertHost(
        store,
        "storage-node-low",
        "storage",
        temp_root / "storage-low",
        4);
    const std::string now = "2026-03-30 00:00:00";
    store.UpsertModelLibraryDownloadJob(naim::ModelLibraryDownloadJobRecord{
        .id = "job-1",
        .status = "queued",
        .phase = "queued",
        .model_id = "model-1",
        .node_name = "",
        .target_root = dst_root.string(),
        .target_subdir = "",
        .detected_source_format = "gguf",
        .desired_output_format = "gguf",
        .source_urls = {FileUrlForPath(source_path)},
        .target_paths = {target_path.string()},
        .quantizations = {},
        .retained_output_paths = {target_path.string()},
        .current_item = "",
        .staging_directory = "",
        .bytes_total = std::nullopt,
        .bytes_done = 0,
        .part_count = 1,
        .keep_base_gguf = true,
        .error_message = "",
        .hidden = false,
        .created_at = now,
        .updated_at = now,
    });
    const fs::path injection_marker = temp_root / "probe-command-injection";
    const fs::path injection_target = dst_root / "unsafe-source.gguf";
    store.UpsertModelLibraryDownloadJob(naim::ModelLibraryDownloadJobRecord{
        .id = "job-shell-injection",
        .status = "queued",
        .phase = "queued",
        .model_id = "model-shell-injection",
        .node_name = "",
        .target_root = dst_root.string(),
        .target_subdir = "",
        .detected_source_format = "gguf",
        .desired_output_format = "gguf",
        .source_urls = {
            "file:///definitely-missing'; touch '" + injection_marker.string() + "'; #"},
        .target_paths = {injection_target.string()},
        .quantizations = {},
        .retained_output_paths = {injection_target.string()},
        .current_item = "",
        .staging_directory = "",
        .bytes_total = std::nullopt,
        .bytes_done = 0,
        .part_count = 1,
        .keep_base_gguf = true,
        .error_message = "",
        .hidden = false,
        .created_at = now,
        .updated_at = now,
    });

    naim::controller::ControllerRequestSupport request_support;
    ModelLibraryService service{ModelLibrarySupport(request_support), tools, hugging_face};
    const auto payload = service.BuildPayload(db_path.string());
    Expect(payload.at("jobs").is_array(), "jobs payload should be an array");
    Expect(payload.at("jobs").size() == 2, "jobs payload should contain persisted queued jobs");
    bool found_worker_node = false;
    bool found_storage_node = false;
    for (const auto& node : payload.at("nodes")) {
      if (node.at("node_name").get<std::string>() == "worker-node-a") {
        found_worker_node =
            node.at("derived_role").get<std::string>() == "compute" &&
            node.at("storage_root").get<std::string>() == dst_root.string();
      }
      if (node.at("node_name").get<std::string>() == "storage-node-a") {
        found_storage_node =
            node.at("derived_role").get<std::string>() == "storage";
      }
    }
    Expect(found_worker_node, "payload should expose connected worker node capacity");
    Expect(found_storage_node, "payload should expose connected storage node capacity");

    bool completed = false;
    for (int attempt = 0; attempt < 50; ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      auto job = store.LoadModelLibraryDownloadJob("job-1");
      Expect(job.has_value(), "persisted model library job should remain loadable");
      if (job->status == "completed") {
        completed = true;
        break;
      }
    }

    Expect(completed, "persisted queued model library job should complete after resume");
    Expect(fs::exists(target_path), "download target should exist");
    Expect(
        ReadFile(target_path) == "persistent-model-library-job",
        "downloaded model payload should match source contents");
    WaitForJobStatus(store, "job-shell-injection", "failed");
    Expect(
        !fs::exists(injection_marker),
        "model source URL must never be interpreted by a command shell");

    // The operator sees the reason when the Hub does not answer.
    const auto inspection_request = JsonRequest(
        "POST", "/api/v1/model-library/inspection", {{"source_repo", "example/model"}});
    for (const bool reachable : {true, false}) {
      const ModelLibraryHttpService inspection(
          ModelLibraryHttpSupport(service),
          naim::controller::HuggingFaceHub([&](const std::string&) -> HttpResponse {
            if (!reachable) {
              throw std::runtime_error("the Hub is closed");
            }
            HttpResponse hub_answer;
            hub_answer.body = R"({"gated":"auto"})";
            return hub_answer;
          }));
      const auto answer = inspection.HandleRequest(
          db_path.string(), naim::controller::RoutedRequest(inspection_request));
      const auto payload = nlohmann::json::parse(answer.value().body);
      Expect(reachable ? answer->status_code == 200 && payload.at("gated") == "auto"
                       : answer->status_code == 409 && payload.at("error").at("message") ==
                                                           "the Hub is closed",
             "the inspection answer is wrong: " + answer->body);
    }

    const fs::path local_hugging_face_root = temp_root / "local-hugging-face";
    const auto hugging_face_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "example/model"},
                {"target_root", local_hugging_face_root.string()},
                {"target_filename", "nested/model.safetensors"},
                {"source_url",
                 "https://huggingface.co/example/model/resolve/revision-1/nested/model.safetensors"},
                {"format", "safetensors"},
            }));
    Expect(
        hugging_face_response.status_code == 202,
        "Hugging Face download should be accepted");
    const auto hugging_face_job_id =
        nlohmann::json::parse(hugging_face_response.body)
            .at("job")
            .at("id")
            .get<std::string>();
    WaitForJobStatus(store, hugging_face_job_id, "completed");
    Expect(
        ReadFile(local_hugging_face_root / "nested" / "model.safetensors") == "xet-model",
        "controller download should use the Hugging Face client for Hub URLs");
    Expect(
        ReadFile(fake_hugging_face_log) == "example/model",
        "controller download should pass the repository to the Hugging Face client");

    const fs::path local_hugging_face_repo_root =
        temp_root / "local-hugging-face-repo";
    const auto hugging_face_repo_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "example/gated-model"},
                {"source_type", "huggingface_repo"},
                {"source_repo", "example/gated-model"},
                {"source_revision", "revision-2"},
                {"target_root", local_hugging_face_repo_root.string()},
                {"target_subdir", "gated-model"},
                {"format", "model-directory"},
            }));
    Expect(
        hugging_face_repo_response.status_code == 202,
        "Hugging Face repository metadata should use the installed client: " +
            hugging_face_repo_response.body);
    const auto hugging_face_repo_job_id =
        nlohmann::json::parse(hugging_face_repo_response.body)
            .at("job")
            .at("id")
            .get<std::string>();
    WaitForJobStatus(store, hugging_face_repo_job_id, "completed");
    Expect(
        ReadFile(local_hugging_face_repo_root / "gated-model" / "config.json") ==
            "xet-model",
        "repository download should retain config.json");
    Expect(
        ReadFile(
            local_hugging_face_repo_root / "gated-model" / "nested" /
            "model.safetensors") == "xet-model",
        "repository download should retain nested model weights");
    Expect(
        ReadFile(local_hugging_face_repo_root / "gated-model" / "hf_quant_config.json") ==
            "xet-model",
        "repository download should retain the quantization metadata");
    Expect(
        ReadFile(local_hugging_face_repo_root / "gated-model" / "tiktoken" /
                 "tokenizer.model") == "xet-model",
        "repository download should retain nested tokenizer models");
    Expect(
        !fs::exists(local_hugging_face_repo_root / "gated-model" / "README.md") &&
            !fs::exists(local_hugging_face_repo_root / "gated-model" / "edit.pt"),
        "repository download should skip files that runtimes do not read");

    const auto node_download_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-node-aware"},
                {"target_node_name", "worker-node-a"},
                {"target_subdir", "node-aware"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
            }));
    Expect(node_download_response.status_code == 202, "node-aware download should be accepted");
    const auto node_download_job_id =
        nlohmann::json::parse(node_download_response.body).at("job").at("id").get<std::string>();
    const auto node_download_job = store.LoadModelLibraryDownloadJob(node_download_job_id);
    Expect(node_download_job.has_value(), "node-aware download job should be persisted");
    Expect(node_download_job->node_name == "worker-node-a",
           "node-aware download job should persist target node_name");
    Expect(node_download_job->status == "queued",
           "node-aware download should wait for hostd assignment");
    const auto node_assignments =
        store.LoadHostAssignments(
            std::make_optional<std::string>("worker-node-a"),
            naim::HostAssignmentStatus::Pending);
    Expect(
        std::any_of(
            node_assignments.begin(),
            node_assignments.end(),
            [&](const naim::HostAssignment& assignment) {
              return assignment.assignment_type == "model-library-download" &&
                     assignment.desired_state_json.find(node_download_job_id) !=
                         std::string::npos;
            }),
        "node-aware download should enqueue hostd model-library-download assignment");

    const auto storage_download_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-storage-aware"},
                {"target_node_name", "storage-node-a"},
                {"target_subdir", "storage-aware"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
            }));
    Expect(storage_download_response.status_code == 202,
           "storage node should be accepted for non-quantized download");
    const auto storage_download_job_id =
        nlohmann::json::parse(storage_download_response.body).at("job").at("id").get<std::string>();
    const auto storage_download_job = store.LoadModelLibraryDownloadJob(storage_download_job_id);
    Expect(storage_download_job.has_value(), "storage download job should be persisted");
    Expect(storage_download_job->node_name == "storage-node-a",
           "storage download job should persist target node_name");
    Expect(storage_download_job->status == "queued",
           "storage download should wait for hostd assignment");
    const auto storage_assignments =
        store.LoadHostAssignments(
            std::make_optional<std::string>("storage-node-a"),
            naim::HostAssignmentStatus::Pending);
	    Expect(
	        std::any_of(
	            storage_assignments.begin(),
	            storage_assignments.end(),
	            [&](const naim::HostAssignment& assignment) {
	              return assignment.assignment_type == "model-library-download" &&
	                     assignment.desired_state_json.find(storage_download_job_id) !=
	                         std::string::npos;
	            }),
	        "storage download should enqueue hostd model-library-download assignment");
    Expect(storage_download_job->transport == "xet",
           "a download without transport should use the Hugging Face client");

    // The download tool selects the transport. The job, the API and the
    // hostd assignment keep it, so a resumed job uses the same transport.
    const auto absolute_destination = CallHttp(
        service, db_path.string(),
        JsonRequest("POST", "/api/v1/model-library/download",
                    nlohmann::json{{"model_id", "model-root-check"},
                                   {"target_node_name", "storage-node-a"},
                                   {"target_subdir", dst_root.string()},
                                   {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                                   {"format", "gguf"}}));
    Expect(absolute_destination.status_code == 400,
           "model destination subdirectories must be relative");

    const auto http_download_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-http-transport"},
                {"target_node_name", "storage-node-a"},
                {"target_subdir", "http-transport"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
                {"transport", "http"},
            }));
    Expect(http_download_response.status_code == 202,
           "a download with the http transport was refused");
    const auto http_job_payload = nlohmann::json::parse(http_download_response.body).at("job");
    Expect(http_job_payload.value("transport", std::string{}) == "http",
           "the job payload did not show the http transport");
    const auto http_job = store.LoadModelLibraryDownloadJob(http_job_payload.at("id").get<std::string>());
    Expect(http_job.has_value() && http_job->transport == "http",
           "the job did not keep the http transport");
    bool http_assignment_found = false;
    for (const auto& assignment : store.LoadHostAssignments(
             std::make_optional<std::string>("storage-node-a"),
             naim::HostAssignmentStatus::Pending)) {
      const auto desired = nlohmann::json::parse(assignment.desired_state_json);
      if (desired.value("job_id", std::string{}) == http_job->id) {
        http_assignment_found = desired.value("transport", std::string{}) == "http";
      }
    }
    Expect(http_assignment_found, "the hostd assignment did not get the http transport");
    const auto bad_transport_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-bad-transport"},
                {"target_node_name", "storage-node-a"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
                {"transport", "ftp"},
            }));
    Expect(bad_transport_response.status_code == 400,
           "an unknown transport was accepted");
	    auto completed_storage_job = *storage_download_job;
	    completed_storage_job.status = "completed";
	    completed_storage_job.phase = "completed";
	    completed_storage_job.bytes_done = source_payload_size;
	    completed_storage_job.bytes_total = source_payload_size;
	    store.UpsertModelLibraryDownloadJob(completed_storage_job);
	    const auto remote_storage_payload = service.BuildPayload(db_path.string());
	    bool found_remote_storage_item = false;
	    for (const auto& item : remote_storage_payload.at("items")) {
	      if (item.at("path").get<std::string>() == completed_storage_job.target_paths.front()) {
	        found_remote_storage_item =
	            item.at("node_name").get<std::string>() == "storage-node-a" &&
	            item.at("size_bytes").get<std::uintmax_t>() == source_payload_size;
	      }
	    }
    Expect(
        found_remote_storage_item,
        "completed storage-node downloads should remain visible without controller-local files");

    auto stopped_remote_job = completed_storage_job;
    stopped_remote_job.status = "stopped";
    stopped_remote_job.phase = "stopped";
    stopped_remote_job.bytes_done = 0;
    store.UpsertModelLibraryDownloadJob(stopped_remote_job);
    const auto remote_resume_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/jobs/resume",
            nlohmann::json{{"job_id", storage_download_job_id}}));
    Expect(
        remote_resume_response.status_code == 202,
        "storage-node download resume should be accepted");
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const auto resumed_remote_job =
        store.LoadModelLibraryDownloadJob(storage_download_job_id);
    Expect(
        resumed_remote_job.has_value() && resumed_remote_job->status == "queued",
        "storage-node download resume should remain queued for hostd");
    Expect(
        !fs::exists(stopped_remote_job.target_paths.front()),
        "storage-node download resume must not write the remote path on the controller");
    const auto resumed_storage_assignments = store.LoadHostAssignments(
        std::make_optional<std::string>("storage-node-a"),
        naim::HostAssignmentStatus::Pending,
        std::make_optional<std::string>("model-library:" + storage_download_job_id));
    Expect(
        resumed_storage_assignments.size() == 1 &&
            resumed_storage_assignments.front().desired_state_json.find(
                storage_download_job_id) != std::string::npos,
        "storage-node download resume should enqueue one replacement hostd assignment");

    const auto implicit_storage_root_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-implicit-storage-root"},
                {"target_root", storage_root.string()},
                {"target_subdir", "implicit-storage-root"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
            }));
    Expect(
        implicit_storage_root_response.status_code == 202,
        "download with a target_root matching one storage node should be accepted");
    const auto implicit_storage_root_job_id =
        nlohmann::json::parse(implicit_storage_root_response.body)
            .at("job")
            .at("id")
            .get<std::string>();
    const auto implicit_storage_root_job =
        store.LoadModelLibraryDownloadJob(implicit_storage_root_job_id);
    Expect(
        implicit_storage_root_job.has_value() &&
            implicit_storage_root_job->node_name == "storage-node-a",
        "matching storage_root should resolve to the storage node assignment target");

    const auto preferred_storage_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-preferred-storage"},
                {"target_subdir", "preferred-storage"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
            }));
    Expect(
        preferred_storage_response.status_code == 202,
        "download without an explicit target should prefer a dedicated storage node");
    const auto preferred_storage_job = store.LoadModelLibraryDownloadJob(
        nlohmann::json::parse(preferred_storage_response.body)
            .at("job")
            .at("id")
            .get<std::string>());
    Expect(
        preferred_storage_job.has_value() &&
            preferred_storage_job->node_name == "storage-node-a",
        "dedicated Storage should win automatic placement while it is available");

    auto unavailable_storage = *store.LoadRegisteredHost("storage-node-a");
    unavailable_storage.session_state = "disconnected";
    store.UpsertRegisteredHost(unavailable_storage);
    service.BuildJobsPayload(db_path.string());
    const auto reassigned_preferred_job =
        store.LoadModelLibraryDownloadJob(preferred_storage_job->id);
    Expect(
        reassigned_preferred_job.has_value() &&
            reassigned_preferred_job->node_name == "worker-node-a" &&
            reassigned_preferred_job->target_root == dst_root.string(),
        "an already queued Storage download should be reassigned to Worker");
    const auto superseded_storage_assignments = store.LoadHostAssignments(
        std::make_optional<std::string>("storage-node-a"),
        naim::HostAssignmentStatus::Superseded,
        std::make_optional<std::string>("model-library:" + preferred_storage_job->id));
    Expect(
        !superseded_storage_assignments.empty(),
        "storage failover should supersede the old Storage assignment");
    const auto worker_failover_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-worker-failover"},
                {"target_subdir", "worker-failover"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
            }));
    Expect(
        worker_failover_response.status_code == 202,
        "Worker should accept model downloads while Storage is unavailable: " +
            worker_failover_response.body);
    const auto worker_failover_job = store.LoadModelLibraryDownloadJob(
        nlohmann::json::parse(worker_failover_response.body)
            .at("job")
            .at("id")
            .get<std::string>());
    Expect(
        worker_failover_job.has_value() &&
            worker_failover_job->node_name == "worker-node-a",
        "automatic placement should fail over from Storage to Worker");
    unavailable_storage.session_state = "connected";
    unavailable_storage.session_expires_at =
        naim::controller::ControllerTimeSupport::SqlTimestampAfterSeconds(600);
    unavailable_storage.last_heartbeat_at =
        naim::controller::ControllerTimeSupport::UtcNowSqlTimestamp();
    store.UpsertRegisteredHost(unavailable_storage);

    const fs::path single_db_path = temp_root / "single-controller.sqlite";
    const fs::path single_storage_root = temp_root / "single-storage";
    fs::create_directories(single_storage_root);
    naim::ControllerStore single_store(single_db_path.string());
    single_store.Initialize();
    UpsertHost(
        single_store,
        "local-hostd",
        "compute",
        single_storage_root,
        500ULL * 1024ULL * 1024ULL * 1024ULL);
    const auto implicit_single_node_response = CallHttp(service,
        single_db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-single-node-default"},
                {"target_subdir", "single-node-default"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
            }));
    Expect(
        implicit_single_node_response.status_code == 202,
        "single-node download should default to the only storage-capable node");
    const auto implicit_single_node_job_id =
        nlohmann::json::parse(implicit_single_node_response.body)
            .at("job")
            .at("id")
            .get<std::string>();
    const auto implicit_single_node_job =
        single_store.LoadModelLibraryDownloadJob(implicit_single_node_job_id);
    Expect(
        implicit_single_node_job.has_value() &&
            implicit_single_node_job->node_name == "local-hostd" &&
            implicit_single_node_job->status == "queued",
        "single-node default download should be queued for local-hostd");

    const fs::path storage_safetensors_source = src_root / "storage-model.safetensors";
    const fs::path storage_chat_template = src_root / "chat_template.jinja";
    {
      std::ofstream out(storage_safetensors_source);
      out << "raw-storage-safetensors";
    }
    {
      std::ofstream out(storage_chat_template);
      out << "{{ messages }}";
    }
    const auto storage_raw_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "google/gemma-raw-storage"},
                {"target_node_name", "storage-node-a"},
                {"target_subdir", "raw-gemma"},
                {"source_urls",
                 nlohmann::json::array(
                     {FileUrlForPath(storage_chat_template),
                      FileUrlForPath(storage_safetensors_source)})},
                {"format", "source"},
            }));
    Expect(
        storage_raw_response.status_code == 202,
        "storage node should accept raw source safetensors downloads");
    const auto storage_raw_job_id =
        nlohmann::json::parse(storage_raw_response.body).at("job").at("id").get<std::string>();
    const auto storage_raw_job = store.LoadModelLibraryDownloadJob(storage_raw_job_id);
    Expect(storage_raw_job.has_value(), "raw storage job should be persisted");
    Expect(
        storage_raw_job->detected_source_format == "safetensors",
        "raw storage job should detect safetensors bundles with chat templates");
    Expect(
        storage_raw_job->desired_output_format == "safetensors",
        "source format should resolve to safetensors output for raw storage jobs");
    Expect(
        storage_raw_job->staging_directory.empty(),
        "raw storage safetensors download should not create a conversion staging directory");
    Expect(
        storage_raw_job->target_paths.size() == 2 &&
            storage_raw_job->target_paths.front().find("chat_template.jinja") != std::string::npos &&
            storage_raw_job->target_paths.back().find("storage-model.safetensors") != std::string::npos,
        "raw storage job should retain source filenames as target paths");


    const fs::path qwen_tts_root =
        src_root / "hf" / "Qwen" / "Qwen3-TTS-12Hz-1.7B-Base" / "resolve" / "main";
    fs::create_directories(qwen_tts_root);
    const fs::path qwen_tts_config = qwen_tts_root / "config.json";
    const fs::path qwen_tts_model = qwen_tts_root / "model-00001-of-00002.safetensors";
    {
      std::ofstream out(qwen_tts_config);
      out << "{}";
    }
    {
      std::ofstream out(qwen_tts_model);
      out << "qwen-tts-model";
    }
    const auto qwen_tts_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "Qwen/Qwen3-TTS-12Hz-1.7B-Base"},
                {"target_node_name", "storage-node-a"},
                {"target_subdir", "tts/Qwen/Qwen3-TTS-12Hz-1.7B-Base"},
                {"source_urls",
                 nlohmann::json::array(
                     {FileUrlForPath(qwen_tts_config), FileUrlForPath(qwen_tts_model)})},
                {"format", "tts/qwen3-tts"},
            }));
    Expect(
        qwen_tts_response.status_code == 202,
        "storage node should accept Qwen3-TTS source bundles");
    const auto qwen_tts_job = store.LoadModelLibraryDownloadJob(
        nlohmann::json::parse(qwen_tts_response.body).at("job").at("id").get<std::string>());
    Expect(qwen_tts_job.has_value(), "Qwen3-TTS job should be persisted");
    Expect(
        qwen_tts_job->desired_output_format == "tts/qwen3-tts" &&
            qwen_tts_job->target_paths.size() == 2 &&
            qwen_tts_job->target_paths.at(0).find("config.json") != std::string::npos &&
            qwen_tts_job->target_paths.at(1).find("model-00001-of-00002.safetensors") !=
                std::string::npos,
        "Qwen3-TTS bundles should preserve model directory files");
    const auto raw_storage_assignments =
        store.LoadHostAssignments(
            std::make_optional<std::string>("storage-node-a"),
            naim::HostAssignmentStatus::Pending);
    Expect(
        std::any_of(
            raw_storage_assignments.begin(),
            raw_storage_assignments.end(),
            [&](const naim::HostAssignment& assignment) {
              return assignment.assignment_type == "model-library-download" &&
                     assignment.desired_state_json.find(storage_raw_job_id) !=
                         std::string::npos &&
                     assignment.desired_state_json.find("storage-model.safetensors") !=
                         std::string::npos;
            }),
        "raw storage safetensors download should enqueue a hostd download assignment");

	    const auto low_capacity_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "model-storage-low"},
                {"target_node_name", "storage-node-low"},
                {"target_subdir", "storage-aware"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
                {"format", "gguf"},
            }));
    Expect(low_capacity_response.status_code == 409,
           "download should reject nodes without enough free capacity");

    const fs::path second_target_path = dst_root / "resume.gguf";
    store.UpsertModelLibraryDownloadJob(naim::ModelLibraryDownloadJobRecord{
        .id = "job-2",
        .status = "queued",
        .phase = "queued",
        .model_id = "model-2",
        .node_name = "",
        .target_root = dst_root.string(),
        .target_subdir = "",
        .detected_source_format = "gguf",
        .desired_output_format = "gguf",
        .source_urls = {FileUrlForPath(source_path)},
        .target_paths = {second_target_path.string()},
        .quantizations = {},
        .retained_output_paths = {second_target_path.string()},
        .current_item = "",
        .staging_directory = "",
        .bytes_total = std::nullopt,
        .bytes_done = 0,
        .part_count = 1,
        .keep_base_gguf = true,
        .error_message = "",
        .hidden = false,
        .created_at = now,
        .updated_at = now,
    });

    const auto stop_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/jobs/stop",
            nlohmann::json{{"job_id", "job-2"}}));
    Expect(stop_response.status_code == 200, "stop download job should succeed");
    auto stopped_job = store.LoadModelLibraryDownloadJob("job-2");
    Expect(stopped_job.has_value(), "stopped job should remain persisted");
    Expect(stopped_job->status == "stopped", "queued job should become stopped");

    const auto resume_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/jobs/resume",
            nlohmann::json{{"job_id", "job-2"}}));
    Expect(resume_response.status_code == 202, "resume download job should be accepted");

    bool resumed_completed = false;
    for (int attempt = 0; attempt < 50; ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      auto job = store.LoadModelLibraryDownloadJob("job-2");
      Expect(job.has_value(), "resumed model library job should remain loadable");
      if (job->status == "completed") {
        resumed_completed = true;
        break;
      }
    }

    Expect(resumed_completed, "stopped model library job should complete after resume");
    Expect(fs::exists(second_target_path), "resumed download target should exist");

    const auto hide_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/jobs/hide",
            nlohmann::json{{"job_id", "job-2"}}));
    Expect(hide_response.status_code == 200, "hide download job should succeed");
    const auto visible_after_hide = service.BuildPayload(db_path.string());
    bool hidden_job_visible = false;
    for (const auto& job : visible_after_hide.at("jobs")) {
      if (job.at("id").get<std::string>() == "job-2") {
        hidden_job_visible = true;
      }
    }
    Expect(
        !hidden_job_visible,
        "hidden download job should disappear from visible payload");
    auto hidden_job = store.LoadModelLibraryDownloadJob("job-2");
    Expect(hidden_job.has_value(), "hidden job should remain in the database");
    Expect(hidden_job->hidden, "hidden job should be marked as hidden");

    const auto delete_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "DELETE",
            "/api/v1/model-library/jobs",
            nlohmann::json{{"job_id", "job-2"}}));
    // The files of a completed download are a library item: the job delete
    // must not remove them.
    Expect(delete_response.status_code == 409,
           "a completed download job must not be deleted: " + delete_response.body);
    Expect(store.LoadModelLibraryDownloadJob("job-2").has_value(),
           "a refused delete must keep the job record");
    Expect(fs::exists(second_target_path),
           "a job delete must not remove the downloaded model file");

#if !defined(_WIN32)
    const fs::path recovered_dir = dst_root / "recovered";
    const fs::path recovered_target = recovered_dir / "recovered.gguf";
    const fs::path recovered_part = recovered_dir / "recovered.gguf.part";
    const fs::path recovered_metadata =
        recovered_dir / ".naim-model-job-job-3.json";
    fs::create_directories(recovered_dir);
    {
      std::ofstream out(recovered_part);
      out << "partial-model-download";
    }
    {
      std::ofstream out(recovered_metadata);
      out << nlohmann::json{
          {"id", "job-3"},
          {"status", "stopped"},
          {"phase", "stopped"},
          {"model_id", "model-3"},
          {"target_root", dst_root.string()},
          {"target_subdir", "recovered"},
          {"detected_source_format", "gguf"},
          {"desired_output_format", "gguf"},
          {"source_urls", nlohmann::json::array({FileUrlForPath(source_path)})},
          {"target_paths", nlohmann::json::array({recovered_target.string()})},
          {"quantizations", nlohmann::json::array()},
          {"retained_output_paths", nlohmann::json::array({recovered_target.string()})},
          {"current_item", "recovered.gguf"},
          {"staging_directory", ""},
          {"bytes_total", 1024},
          {"bytes_done", 0},
          {"part_count", 1},
          {"keep_base_gguf", true},
          {"error_message", ""},
          {"hidden", false},
          {"created_at", now},
          {"updated_at", now},
      }.dump(2);
    }
    auto tools_with_root = tools;
    tools_with_root.library_roots = {dst_root.string()};
    ModelLibraryService recovery_service{ModelLibrarySupport(request_support), tools_with_root,
                                         hugging_face};
    const auto recovered_payload = recovery_service.BuildPayload(db_path.string());
    auto recovered_job = store.LoadModelLibraryDownloadJob("job-3");
    Expect(recovered_job.has_value(), "metadata-backed job should be restored into the database");
    Expect(recovered_job->status == "stopped", "restored metadata job should preserve status");
    Expect(
        recovered_job->bytes_done == fs::file_size(recovered_part),
        "restored metadata job should recover bytes_done from partial file");
    bool recovered_job_visible = false;
    for (const auto& job : recovered_payload.at("jobs")) {
      if (job.at("id").get<std::string>() == "job-3") {
        recovered_job_visible = true;
      }
    }
    Expect(
        recovered_job_visible,
        "metadata-backed job should be visible in jobs payload after recovery");

    // A new download of the same file writes to the same partial file. A
    // delete of the old stopped job must keep that file.
    naim::ModelLibraryDownloadJobRecord same_target_job;
    same_target_job.id = "job-3-again";
    same_target_job.status = "running";
    same_target_job.phase = "running";
    same_target_job.model_id = "model-3";
    same_target_job.target_root = dst_root.string();
    same_target_job.target_subdir = "recovered";
    same_target_job.target_paths = {recovered_target.string()};
    same_target_job.created_at = now;
    same_target_job.updated_at = now;
    store.UpsertModelLibraryDownloadJob(same_target_job);
    const auto shared_delete = CallHttp(service,
        db_path.string(),
        JsonRequest("DELETE", "/api/v1/model-library/jobs", {{"job_id", "job-3"}}));
    Expect(shared_delete.status_code == 200,
           "a stopped job delete should succeed: " + shared_delete.body);
    Expect(!store.LoadModelLibraryDownloadJob("job-3").has_value(),
           "the deleted job record must go at once");
    Expect(fs::exists(recovered_part),
           "a job delete must keep the partial file of another job");
    Expect(nlohmann::json::parse(shared_delete.body).at("kept_paths") ==
               nlohmann::json::array({recovered_part.string()}),
           "the response must name the kept partial file");

    // A completed job of the same file does not write to the partial file, so
    // the delete removes it.
    same_target_job.status = "stopped";
    same_target_job.phase = "stopped";
    store.UpsertModelLibraryDownloadJob(same_target_job);
    naim::ModelLibraryDownloadJobRecord completed_same_target = same_target_job;
    completed_same_target.id = "job-3-completed";
    completed_same_target.status = "completed";
    completed_same_target.phase = "completed";
    store.UpsertModelLibraryDownloadJob(completed_same_target);
    {
      std::ofstream out(recovered_target);
      out << "complete-file";
    }
    const auto own_delete = CallHttp(service,
        db_path.string(),
        JsonRequest("DELETE", "/api/v1/model-library/jobs", {{"job_id", "job-3-again"}}));
    Expect(own_delete.status_code == 200, "own partial delete should succeed: " + own_delete.body);
    Expect(!fs::exists(recovered_part), "a job delete must remove its own partial file");
    Expect(fs::exists(recovered_target), "a job delete must keep a complete file");
    Expect(store.LoadModelLibraryDownloadJob("job-3-completed").has_value(),
           "a job delete must keep the records of other jobs");
    store.DeleteModelLibraryDownloadJob("job-3-completed");
    fs::remove(recovered_target, error);

    const fs::path resumable_source_path = src_root / "resumable.gguf";
    const fs::path resumed_target_path = dst_root / "resumable.gguf";
    const fs::path resumed_part_path = dst_root / "resumable.gguf.part";
    {
      std::ofstream out(resumable_source_path, std::ios::binary);
      const std::string chunk = "resume-download-payload-";
      for (int index = 0; index < 40000; ++index) {
        out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
      }
    }
    {
      std::ofstream out(resumed_part_path, std::ios::binary);
      out << std::string(200000, 'x');
    }
    store.UpsertModelLibraryDownloadJob(naim::ModelLibraryDownloadJobRecord{
        .id = "job-5",
        .status = "stopped",
        .phase = "stopped",
        .model_id = "model-5",
        .node_name = "",
        .target_root = dst_root.string(),
        .target_subdir = "",
        .detected_source_format = "gguf",
        .desired_output_format = "gguf",
        .source_urls = {FileUrlForPath(resumable_source_path)},
        .target_paths = {resumed_target_path.string()},
        .quantizations = {},
        .retained_output_paths = {resumed_target_path.string()},
        .current_item = resumed_target_path.filename().string(),
        .staging_directory = "",
        .bytes_total = fs::file_size(resumable_source_path),
        .bytes_done = fs::file_size(resumed_part_path),
        .part_count = 1,
        .keep_base_gguf = true,
        .error_message = "",
        .hidden = false,
        .created_at = now,
        .updated_at = now,
    });
    const auto resumable_resume_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/jobs/resume",
            nlohmann::json{{"job_id", "job-5"}}));
    Expect(
        resumable_resume_response.status_code == 202,
        "resume on partial download should be accepted");
    bool resumable_completed = false;
    for (int attempt = 0; attempt < 50; ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      auto job = store.LoadModelLibraryDownloadJob("job-5");
      Expect(job.has_value(), "resumed partial job should remain persisted");
      if (job->status == "completed") {
        resumable_completed = true;
        break;
      }
    }
    Expect(
        resumable_completed,
        "the restarted download should complete after replacing the old partial file");
    Expect(fs::exists(resumed_target_path), "resumed target should exist");
    Expect(
        !fs::exists(resumed_part_path),
        "the old partial file should be absent after completion");
    Expect(
        ReadFile(resumed_target_path) == ReadFile(resumable_source_path),
        "the restarted download should replace the old partial file contents");

    {
      auto stale_job = *store.LoadModelLibraryDownloadJob("job-5");
      stale_job.id = "job-stale-same-size";
      stale_job.status = "stopped";
      stale_job.phase = "stopped";
      store.UpsertModelLibraryDownloadJob(stale_job);
      {
        std::ofstream out(resumed_target_path, std::ios::binary);
        out << std::string(fs::file_size(resumable_source_path), 'x');
      }
      const auto response = CallHttp(service,
          db_path.string(),
          JsonRequest("POST", "/api/v1/model-library/jobs/resume",
                      {{"job_id", stale_job.id}}));
      Expect(response.status_code == 202, "the stale-target download should be accepted");
      WaitForJobStatus(store, stale_job.id, "completed");
      Expect(ReadFile(resumed_target_path) == ReadFile(resumable_source_path),
             "a download should replace an existing target of the same size");
    }

    const fs::path multipart_dir = dst_root / "multipart";
    fs::create_directories(multipart_dir);
    const fs::path part1 = multipart_dir / "Qwen3.5-122B-00001-of-00002.gguf";
    const fs::path part2 = multipart_dir / "Qwen3.5-122B-00002-of-00002.gguf";
    {
      std::ofstream out(part1);
      out << "multipart-part-1";
    }
    store.UpsertModelLibraryDownloadJob(naim::ModelLibraryDownloadJobRecord{
        .id = "job-4",
        .status = "running",
        .phase = "running",
        .model_id = "model-4",
        .node_name = "",
        .target_root = dst_root.string(),
        .target_subdir = "multipart",
        .detected_source_format = "gguf",
        .desired_output_format = "gguf",
        .source_urls = {FileUrlForPath(source_path), FileUrlForPath(source_path)},
        .target_paths = {part1.string(), part2.string()},
        .quantizations = {},
        .retained_output_paths = {part1.string(), part2.string()},
        .current_item = part1.filename().string(),
        .staging_directory = "",
        .bytes_total = 2048,
        .bytes_done = 512,
        .part_count = 2,
        .keep_base_gguf = true,
        .error_message = "",
        .hidden = false,
        .created_at = now,
        .updated_at = now,
    });

    const auto payload_with_running_multipart = service.BuildPayload(db_path.string());
    bool found_running_multipart_entry = false;
    for (const auto& item : payload_with_running_multipart.at("items")) {
      if (item.value("name", std::string{}) == "Qwen3.5-122B" &&
          item.value("kind", std::string{}) == "multipart-gguf") {
        found_running_multipart_entry = true;
        break;
      }
    }
    Expect(
        !found_running_multipart_entry,
        "multipart model with unfinished download job must not appear in catalog");

    {
      std::ofstream out(part2);
      out << "multipart-part-2";
    }
    store.UpsertModelLibraryDownloadJob(naim::ModelLibraryDownloadJobRecord{
        .id = "job-4",
        .status = "completed",
        .phase = "completed",
        .model_id = "model-4",
        .node_name = "",
        .target_root = dst_root.string(),
        .target_subdir = "multipart",
        .detected_source_format = "gguf",
        .desired_output_format = "gguf",
        .source_urls = {FileUrlForPath(source_path), FileUrlForPath(source_path)},
        .target_paths = {part1.string(), part2.string()},
        .quantizations = {},
        .retained_output_paths = {part1.string(), part2.string()},
        .current_item = "",
        .staging_directory = "",
        .bytes_total = 2048,
        .bytes_done = 2048,
        .part_count = 2,
        .keep_base_gguf = true,
        .error_message = "",
        .hidden = false,
        .created_at = now,
        .updated_at = now,
    });
    const auto payload_with_completed_multipart = service.BuildPayload(db_path.string());
    bool found_completed_multipart_entry = false;
    for (const auto& item : payload_with_completed_multipart.at("items")) {
      if (item.value("name", std::string{}) == "Qwen3.5-122B" &&
          item.value("kind", std::string{}) == "multipart-gguf" &&
          item.value("part_count", 0) == 2) {
        found_completed_multipart_entry = true;
        break;
      }
    }
    Expect(
        found_completed_multipart_entry,
        "completed multipart model should appear in catalog after all parts finish");
#endif

    const fs::path safetensors_source = src_root / "sample-model.safetensors";
    {
      std::ofstream out(safetensors_source);
      out << "safetensors-payload";
    }
    auto tools_without_quantize = tools;
    tools_without_quantize.quantize.clear();
    const ModelLibraryService converting_service{ModelLibrarySupport(request_support),
                                                 tools_without_quantize, hugging_face};
    const auto conversion_response = CallHttp(converting_service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "google/gemma-4-E2B"},
                {"target_root", dst_root.string()},
                {"target_subdir", "converted-base"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(safetensors_source)})},
                {"format", "gguf"},
                {"quantizations", nlohmann::json::array()},
                {"keep_base_gguf", true},
            }));
    Expect(conversion_response.status_code == 202, "safetensors conversion job should be accepted");
    const auto conversion_job_id =
        nlohmann::json::parse(conversion_response.body).at("job").at("id").get<std::string>();
    const auto completed_conversion_job = WaitForJobStatus(store, conversion_job_id, "completed");
    const fs::path converted_base_path = dst_root / "converted-base" / "gemma-4-E2B.gguf";
    Expect(
        completed_conversion_job.job_kind == "download",
        "base conversion job should persist as a download job");
    Expect(fs::exists(converted_base_path), "converted base GGUF should exist");
    Expect(
        ReadFile(converted_base_path) == "GGUF:safetensors-payload",
        "converted base GGUF should come from fake converter output");
    Expect(
        completed_conversion_job.phase == "completed",
        "completed conversion job should expose completed phase");
    Expect(
        !completed_conversion_job.staging_directory.empty(),
        "conversion job should persist its staging directory");
    Expect(
        !fs::exists(completed_conversion_job.staging_directory),
        "staging directory should be removed after successful conversion");

    const auto normalized_download_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "google/gemma-4-E2B"},
                {"target_root", dst_root.string()},
                {"target_subdir", "converted-ignored-quants"},
                {"source_urls", nlohmann::json::array({FileUrlForPath(safetensors_source)})},
                {"format", "gguf"},
                {"quantizations", nlohmann::json::array({"Q4_K_M", "Q8_0"})},
                {"keep_base_gguf", false},
            }));
    Expect(
        normalized_download_response.status_code == 202,
        "download with deprecated quantization options should still be accepted");
    const auto normalized_download_job_id =
        nlohmann::json::parse(normalized_download_response.body).at("job").at("id").get<std::string>();
    const auto normalized_download_job =
        WaitForJobStatus(store, normalized_download_job_id, "completed");
    const fs::path quantized_root = dst_root / "converted-ignored-quants";
    Expect(
        normalized_download_job.quantizations.empty(),
        "download jobs should normalize quantizations away from upload flow");
    Expect(
        fs::exists(quantized_root / "gemma-4-E2B.gguf"),
        "upload flow should retain only the base GGUF");
    Expect(
        !fs::exists(quantized_root / "gemma-4-E2B-Q4_K_M.gguf"),
        "upload flow should no longer emit quantized variants");

    const auto quantized_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/quantize",
            nlohmann::json{
                {"source_path", converted_base_path.string()},
                {"replace_existing", true},
            }));
    Expect(
        quantized_response.status_code == 202,
        "dedicated quantization job should accept the default Q8_0 preset");
    const auto quantized_job_id =
        nlohmann::json::parse(quantized_response.body).at("job").at("id").get<std::string>();
    const auto completed_quantized_job = WaitForJobStatus(store, quantized_job_id, "completed");
    Expect(
        completed_quantized_job.job_kind == "quantization",
        "quantization endpoint should persist job_kind=quantization");
    Expect(
        completed_quantized_job.node_name == "worker-node-a",
        "quantization job should persist the worker node that stores the source model");
    Expect(
        fs::exists(dst_root / "converted-base" / "gemma-4-E2B-Q8_0.gguf"),
        "Q8_0 output should exist after dedicated quantization");
    Expect(
        completed_quantized_job.retained_output_paths.size() == 1,
        "quantization job should persist one retained output path");
    {
      std::ofstream out(dst_root / "converted-base" / "gemma-4-E2B-Q8_0.gguf", std::ios::trunc);
      out << "stale-quantized-output";
    }
    const auto replaced_quantized_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/quantize",
            nlohmann::json{
                {"source_path", converted_base_path.string()},
                {"replace_existing", true},
            }));
    Expect(
        replaced_quantized_response.status_code == 202,
        "re-quantization should be accepted for the same source/type");
    const auto replaced_quantized_job_id =
        nlohmann::json::parse(replaced_quantized_response.body).at("job").at("id").get<std::string>();
    const auto replaced_quantized_job =
        WaitForJobStatus(store, replaced_quantized_job_id, "completed");
    Expect(
        ReadFile(dst_root / "converted-base" / "gemma-4-E2B-Q8_0.gguf") ==
            "Q8_0:GGUF:safetensors-payload",
        "re-quantization should replace the previous quantized variant contents");
    Expect(
        replaced_quantized_job.job_kind == "quantization",
        "replacement quantization should remain a quantization job");

    const auto normalized_fp16_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/quantize",
            nlohmann::json{
                {"source_path", converted_base_path.string()},
                {"quantization", "fp16"},
                {"replace_existing", true},
            }));
    Expect(
        normalized_fp16_response.status_code == 202,
        "FP16 should be accepted as a supported quantization alias");
    const auto normalized_fp16_job_id =
        nlohmann::json::parse(normalized_fp16_response.body).at("job").at("id").get<std::string>();
    const auto normalized_fp16_job =
        WaitForJobStatus(store, normalized_fp16_job_id, "completed");
    Expect(
        fs::exists(dst_root / "converted-base" / "gemma-4-E2B-FP16.gguf"),
        "FP16 output should exist after explicit FP16 quantization");
    Expect(
        ReadFile(dst_root / "converted-base" / "gemma-4-E2B-FP16.gguf") ==
            "FP16:GGUF:safetensors-payload",
        "explicit FP16 quantization should preserve normalized output naming");
    Expect(
        normalized_fp16_job.quantizations ==
            std::vector<std::string>{"FP16"},
        "FP16 quantization jobs should persist canonical quantization names");

    const fs::path storage_base_path = storage_root / "storage-aware" / "model-storage-aware.gguf";
    fs::create_directories(storage_base_path.parent_path());
    {
      std::ofstream out(storage_base_path);
      out << "storage-node-base-gguf";
    }
    const auto storage_quantization_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/quantize",
            nlohmann::json{
                {"source_path", storage_base_path.string()},
                {"replace_existing", true},
            }));
    Expect(
        storage_quantization_response.status_code == 409,
        "quantization should reject base GGUF files that live on storage nodes");

    const fs::path vllm_model_dir = dst_root / "qwen-vllm-model";
    fs::create_directories(vllm_model_dir);
    {
      std::ofstream out(vllm_model_dir / "config.json");
      out << "{\"architectures\":[\"FakeVllmModel\"]}";
    }
    {
      std::ofstream out(vllm_model_dir / "model-00001-of-00001.safetensors");
      out << "fake-vllm-weights";
    }
    const fs::path vllm_scales_dir = dst_root / "qwen-vllm-fp8-scales";
    const auto vllm_fp8_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/quantize",
            nlohmann::json{
                {"source_path", vllm_model_dir.string()},
                {"quantization", "vllm_fp8_scales"},
                {"output_dir", vllm_scales_dir.string()},
                {"replace_existing", true},
            }));
    Expect(
        vllm_fp8_response.status_code == 202,
        "vLLM FP8 scale calibration job should be accepted");
    const auto vllm_fp8_job_id =
        nlohmann::json::parse(vllm_fp8_response.body).at("job").at("id").get<std::string>();
    const auto completed_vllm_fp8_job = WaitForJobStatus(store, vllm_fp8_job_id, "completed");
    Expect(
        completed_vllm_fp8_job.job_kind == "quantization",
        "vLLM FP8 scale calibration should persist as a quantization job");
    Expect(
        completed_vllm_fp8_job.desired_output_format == "vllm/fp8-scales",
        "vLLM FP8 scale calibration should persist its output format");
    Expect(
        completed_vllm_fp8_job.quantizations == std::vector<std::string>{"VLLM_FP8_SCALES"},
        "vLLM FP8 scale calibration should persist canonical quantization name");
    Expect(
        completed_vllm_fp8_job.retained_output_paths ==
            std::vector<std::string>{vllm_scales_dir.string()},
        "vLLM FP8 scale calibration should expose retained artifact directory");
    Expect(
        fs::exists(vllm_scales_dir / "model.safetensors"),
        "vLLM FP8 scale calibration should retain model.safetensors");
    Expect(
        fs::exists(vllm_scales_dir / "manifest.json"),
        "vLLM FP8 scale calibration should retain manifest.json");
    Expect(
        ReadFile(vllm_scales_dir / "model.safetensors") ==
            "fp8-scales:" + vllm_model_dir.string(),
        "vLLM FP8 scale calibration should run the calibrator command");

    const fs::path mixed_config_path = src_root / "config.json";
    const fs::path mixed_tokenizer_path = src_root / "tokenizer.json";
    {
      std::ofstream out(mixed_config_path);
      out << "{\"architectures\":[\"FakeModel\"]}";
    }
    {
      std::ofstream out(mixed_tokenizer_path);
      out << "{\"tokenizer\":\"fake\"}";
    }
    const auto mixed_bundle_response = CallHttp(service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "google/gemma-4-31B-it"},
                {"target_root", dst_root.string()},
                {"target_subdir", "converted-mixed"},
                {"source_urls",
                 nlohmann::json::array(
                     {FileUrlForPath(mixed_config_path),
                      FileUrlForPath(mixed_tokenizer_path),
                      FileUrlForPath(safetensors_source)})},
                {"format", "gguf"},
                {"quantizations", nlohmann::json::array()},
                {"keep_base_gguf", true},
            }));
    Expect(
        mixed_bundle_response.status_code == 202,
        "mixed HF metadata plus safetensors bundle should be accepted");
    const auto mixed_job_id =
        nlohmann::json::parse(mixed_bundle_response.body).at("job").at("id").get<std::string>();
    const auto completed_mixed_job = WaitForJobStatus(store, mixed_job_id, "completed");
    Expect(
        completed_mixed_job.detected_source_format == "safetensors",
        "mixed HF metadata bundle should persist safetensors source format");
    Expect(
        fs::exists(dst_root / "converted-mixed" / "gemma-4-31B-it.gguf"),
        "mixed HF metadata bundle should still produce a GGUF output");

    auto failing_tools = tools;
    failing_tools.quantize = fake_quantize_fail.string();
    const ModelLibraryService failing_service{ModelLibrarySupport(request_support), failing_tools,
                                              hugging_face};
    const auto failed_quantized_response = CallHttp(failing_service,
        db_path.string(),
        JsonRequest(
            "POST",
            "/api/v1/model-library/quantize",
            nlohmann::json{
                {"source_path", converted_base_path.string()},
                {"quantization", "Q5_K_M"},
                {"replace_existing", true},
            }));
    Expect(
        failed_quantized_response.status_code == 202,
        "failed quantization job should still be accepted");
    const auto failed_job_id =
        nlohmann::json::parse(failed_quantized_response.body).at("job").at("id").get<std::string>();
    const auto failed_job = WaitForJobStatus(store, failed_job_id, "failed");
    Expect(
        failed_job.phase == "quantizing",
        "failed quantization job should preserve failing phase");
    Expect(
        failed_job.job_kind == "quantization",
        "failed dedicated quantization job should still persist quantization job kind");
    Expect(
        !failed_job.staging_directory.empty() && fs::exists(failed_job.staging_directory),
        "failed quantization job should retain staging directory for inspection or resume");

    const fs::path remote_model_directory =
        storage_root / "protoLabsAI" / "Qwen3.6-35B-A3B";
    fs::create_directories(remote_model_directory);
    const fs::path remote_config = remote_model_directory / "config.json";
    const fs::path remote_template = remote_model_directory / "chat_template.jinja";
    const fs::path remote_weights = remote_model_directory / "model.safetensors";
    {
      std::ofstream out(remote_config);
      out << "{\"architectures\":[\"Qwen3_6ForCausalLM\"]}";
    }
    {
      std::ofstream out(remote_template);
      out << "{{ messages }}";
    }
    {
      std::ofstream out(remote_weights);
      out << "weights";
    }
    store.UpsertModelLibraryDownloadJob(naim::ModelLibraryDownloadJobRecord{
        .id = "job-model-directory-catalog",
        .status = "completed",
        .phase = "completed",
        .model_id = "protoLabsAI/Qwen3.6-35B-A3B",
        .node_name = "storage-node-a",
        .target_root = storage_root.string(),
        .target_subdir = "protoLabsAI/Qwen3.6-35B-A3B",
        .detected_source_format = "model-directory",
        .desired_output_format = "model-directory",
        .source_urls = {"https://huggingface.co/example/config.json"},
        .target_paths = {
            remote_config.string(), remote_template.string(), remote_weights.string()},
        .quantizations = {},
        .retained_output_paths = {
            remote_config.string(), remote_template.string(), remote_weights.string()},
        .current_item = "",
        .staging_directory = "",
        .bytes_total = 128,
        .bytes_done = 128,
        .part_count = 3,
        .keep_base_gguf = true,
        .error_message = "",
        .hidden = false,
        .created_at = now,
        .updated_at = now,
    });
    const auto model_directory_payload = service.BuildPayload(db_path.string());
    int model_directory_entries = 0;
    bool found_template_entry = false;
    for (const auto& item : model_directory_payload.at("items")) {
      if (item.value("path", std::string{}) == remote_model_directory.string()) {
        ++model_directory_entries;
        Expect(
            item.value("format", std::string{}) == "model-directory",
            "recognized model directory should retain its catalog format");
      }
      if (item.value("name", std::string{}) == "chat_template.jinja") {
        found_template_entry = true;
      }
    }
    Expect(
        model_directory_entries == 1,
        "completed model-directory job should produce one catalog entry");
    Expect(
        !found_template_entry,
        "model support files should not appear as separate catalog entries");

    const fs::path remote_only_root = temp_root / "remote-model-store";
    const fs::path remote_only_directory =
        remote_only_root / "org" / "remote-qwen";
    store.UpsertModelLibraryDownloadJob(naim::ModelLibraryDownloadJobRecord{
        .id = "job-remote-model-directory-catalog",
        .status = "completed",
        .phase = "completed",
        .model_id = "org/remote-qwen",
        .node_name = "remote-storage-node",
        .target_root = remote_only_root.string(),
        .target_subdir = "org/remote-qwen",
        .detected_source_format = "model-directory",
        .desired_output_format = "model-directory",
        .source_urls = {"https://huggingface.co/example/config.json"},
        .target_paths = {(remote_only_directory / "config.json").string()},
        .retained_output_paths = {
            (remote_only_directory / "config.json").string()},
        .bytes_total = 64,
        .bytes_done = 64,
        .part_count = 1,
        .keep_base_gguf = true,
        .created_at = now,
        .updated_at = now,
    });
    const auto remote_only_payload = service.BuildPayload(db_path.string());
    const auto remote_only_item = std::find_if(
        remote_only_payload.at("items").begin(),
        remote_only_payload.at("items").end(),
        [&](const auto& item) {
          return item.value("path", std::string{}) ==
                 remote_only_directory.string();
        });
    Expect(
        remote_only_item != remote_only_payload.at("items").end() &&
            remote_only_item->value("format", std::string{}) ==
                "model-directory",
        "remote completed model-directory job should remain one directory item");

    const auto host_keys = naim::GenerateSigningKeypair();
    auto auth_host = store.LoadRegisteredHost("storage-node-a");
    Expect(auth_host.has_value(), "storage host is required for HF auth test");
    auth_host->public_key_base64 = host_keys.public_key_base64;
    store.UpsertRegisteredHost(*auth_host);
    const auto auth_home = temp_root / "hf-auth";
    fs::create_directories(auth_home);
    const std::string test_token = "hf_test_read_token_1234567890";
    {
      std::ofstream out(auth_home / "token");
      out << test_token << "\n";
    }
    fs::permissions(
        auth_home / "token", fs::perms::owner_read | fs::perms::owner_write,
        fs::perm_options::replace);
    auto signed_in = hugging_face;
    signed_in.home = auth_home.string();
    const ModelLibraryService gated_service{ModelLibrarySupport(request_support), tools, signed_in};
    const auto gated_response = CallHttp(gated_service,
        db_path.string(),
        JsonRequest(
            "POST", "/api/v1/model-library/download",
            nlohmann::json{
                {"model_id", "test/gated-model"},
                {"target_node_name", "storage-node-a"},
                {"target_subdir", "model-directory/test/gated-model"},
                {"source_urls",
                 nlohmann::json::array(
                     {"https://huggingface.co/test/gated-model/resolve/main/config.json",
                      "https://huggingface.co/test/gated-model/resolve/main/model.safetensors"})},
                {"format", "model-directory"},
            }));
    Expect(gated_response.status_code == 202,
           "gated model import should queue on storage: " + gated_response.body);
    const auto gated_job_id =
        nlohmann::json::parse(gated_response.body).at("job").at("id").get<std::string>();
    const auto assignments = store.LoadHostAssignments(
        "storage-node-a", std::nullopt);
    const auto download_assignment = std::find_if(
        assignments.begin(), assignments.end(), [&](const auto& assignment) {
          return assignment.plane_name == "model-library:" + gated_job_id;
        });
    Expect(download_assignment != assignments.end(),
           "gated model import must queue on the storage host");
    Expect(download_assignment->desired_state_json.find(test_token) == std::string::npos,
           "download assignment must not contain a plain HF token");
    const auto sealed = nlohmann::json::parse(download_assignment->desired_state_json)
                            .at("sealed_hugging_face_token")
                            .get<std::string>();
    Expect(naim::OpenSealedWithSigningPrivateKeyBase64(
               sealed, host_keys.private_key_base64) == test_token,
           "storage Hostd key must open the queued token");

    const auto protected_model = dst_root / "protected-delete.gguf";
    { std::ofstream output(protected_model); output << "GGUF-cleanup-fixture"; }
    const ModelLibraryService deleting_service{ModelLibrarySupport(request_support),
                                               tools_with_root, hugging_face};
    naim::ModelTrainingJobRecord active_model_user;
    active_model_user.id = "active-library-consumer";
    active_model_user.status = "running";
    active_model_user.base_model_path = protected_model.string();
    store.UpsertModelTrainingJob(active_model_user);
    const auto delete_input = JsonRequest("DELETE", "/api/v1/model-library", {{"path", protected_model.string()}});
    Expect(CallHttp(deleting_service, db_path.string(), delete_input).status_code == 409 &&
               fs::exists(protected_model),
           "general deletion removed an active training model");
    active_model_user.base_model_path.clear();
    active_model_user.training_config_json = nlohmann::json{{"executor_inputs", {{"model", {{"path", protected_model.string()}}}}}}.dump();
    store.UpsertModelTrainingJob(active_model_user);
    Expect(CallHttp(deleting_service, db_path.string(), delete_input).status_code == 409 &&
               fs::exists(protected_model),
           "general deletion ignored a nested executor input");
    active_model_user.status = "completed"; store.UpsertModelTrainingJob(active_model_user);
    Expect(CallHttp(deleting_service, db_path.string(), delete_input).status_code == 202,
           "an unused ordinary model could not be deleted");
    for (int attempt = 0; attempt < 80 && fs::exists(protected_model); ++attempt) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    Expect(!fs::exists(protected_model), "the deletion job left the model file");

    // A model of a completed download on another node. The Controller host
    // has no files, so only the Hostd of that node can delete them. A local
    // remove of the missing path must not be reported as a deletion.
    const std::string remote_root = "/naim-remote-only-test/storage";
    const std::string remote_item = remote_root + "/models/remote-diagnostic";
    naim::ModelLibraryDownloadJobRecord remote_job;
    remote_job.id = "remote-delete-job";
    remote_job.status = "completed";
    remote_job.phase = "completed";
    remote_job.model_id = "test/remote-diagnostic";
    remote_job.node_name = "storage-node-a";
    remote_job.desired_output_format = "model-directory";
    remote_job.target_root = remote_root;
    remote_job.target_subdir = "models/remote-diagnostic";
    remote_job.target_paths = {remote_item + "/config.json"};
    remote_job.created_at = "2026-11-21 00:00:00";
    remote_job.updated_at = remote_job.created_at;
    store.UpsertModelLibraryDownloadJob(remote_job);
    const auto catalog_has_remote_item = [&]() {
      // Keep the payload: a range-for over a member of a temporary dangles.
      const auto payload = service.BuildPayload(db_path.string());
      for (const auto& item : payload.at("items")) {
        if (item.at("path").get<std::string>() == remote_item) return true;
      }
      return false;
    };
    Expect(catalog_has_remote_item(), "the remote download must be in the catalog");
    const auto remote_delete = CallHttp(service,
        db_path.string(),
        JsonRequest("DELETE", "/api/v1/model-library", {{"path", remote_item}}));
    Expect(remote_delete.status_code == 202,
           "a model on another node must be queued to its Hostd: " + remote_delete.body);
    Expect(nlohmann::json::parse(remote_delete.body).at("status") == "queued",
           "a queued remote delete must not report a deletion");
    const auto find_delete_assignment = [&](const std::string& job_id) {
      std::optional<naim::HostAssignment> found;
      for (const auto& assignment : store.LoadHostAssignments("storage-node-a", std::nullopt)) {
        if (assignment.assignment_type != "model-library-delete") continue;
        const auto payload = nlohmann::json::parse(assignment.desired_state_json);
        for (const auto& id : payload.at("job_ids")) {
          if (id == job_id) found = assignment;
        }
      }
      return found;
    };
    const auto remote_assignment = find_delete_assignment(remote_job.id);
    Expect(remote_assignment.has_value() &&
               remote_assignment->status == naim::HostAssignmentStatus::Pending,
           "the remote delete must be a pending Hostd assignment");
    Expect(nlohmann::json::parse(remote_assignment->desired_state_json).at("paths") ==
               nlohmann::json::array({remote_item}),
           "the remote delete must name the item path");
    Expect(catalog_has_remote_item(), "the item must stay until the node reports the delete");
    ModelLibraryService::ApplyRemoteDeleteResult(store, *remote_assignment, false, "disk error");
    const auto deletion_id =
        nlohmann::json::parse(remote_delete.body).at("job").at("id").get<std::string>();
    const auto failed_deletion = store.LoadModelLibraryDownloadJob(deletion_id);
    Expect(store.LoadModelLibraryDownloadJob(remote_job.id).has_value() &&
               failed_deletion && failed_deletion->status == "failed" &&
               failed_deletion->error_message.find("disk error") != std::string::npos,
           "a failed remote delete must keep the download and the error");
    ModelLibraryService::ApplyRemoteDeleteResult(store, *remote_assignment, true, "");
    Expect(!store.LoadModelLibraryDownloadJob(remote_job.id).has_value() &&
               !catalog_has_remote_item(),
           "an applied remote delete must remove the item from the catalog");
    Expect(CallHttp(service,
                   db_path.string(),
                   JsonRequest("DELETE", "/api/v1/model-library", {{"path", remote_item}}))
                   .status_code == 404,
           "a deleted remote item must not be found again");

    // A failed download on another node: its partial files are on that node.
    naim::ModelLibraryDownloadJobRecord failed_remote_download = remote_job;
    failed_remote_download.id = "remote-failed-download";
    failed_remote_download.status = "failed";
    failed_remote_download.phase = "failed";
    failed_remote_download.desired_output_format = "gguf";
    failed_remote_download.target_subdir.clear();
    failed_remote_download.target_paths = {remote_root + "/gguf/partial.gguf"};
    store.UpsertModelLibraryDownloadJob(failed_remote_download);
    const auto remote_job_delete = CallHttp(service,
        db_path.string(),
        JsonRequest("DELETE", "/api/v1/model-library/jobs",
                    {{"job_id", failed_remote_download.id}}));
    Expect(remote_job_delete.status_code == 202,
           "a download on another node must be deleted by its Hostd: " + remote_job_delete.body);
    std::optional<naim::HostAssignment> job_assignment;
    for (const auto& assignment : store.LoadHostAssignments("storage-node-a", std::nullopt)) {
      if (assignment.assignment_type == "model-library-delete" &&
          nlohmann::json::parse(assignment.desired_state_json).value("item_path", "") ==
              remote_root + "/gguf/partial.gguf.part") {
        job_assignment = assignment;
      }
    }
    Expect(job_assignment.has_value() &&
               nlohmann::json::parse(job_assignment->desired_state_json).at("paths") ==
                   nlohmann::json::array({remote_root + "/gguf/partial.gguf.part"}),
           "the remote job delete must name only the partial path");
    Expect(!store.LoadModelLibraryDownloadJob(failed_remote_download.id).has_value(),
           "the job record must go at once, so the list does not wait for the node");

    unsetenv("NAIM_HF_TEST_LOG");

    fs::remove_all(temp_root, error);
    std::cout << "model library service tests passed\n";
    return 0;

}
