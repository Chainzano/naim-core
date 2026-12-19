#pragma once

#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/control/model/hugging_face_hub_transport.h"

namespace naim::controller {

// Reads what a public Hugging Face repository has, before a download.
class HuggingFaceHub final {
 public:
  using GetFn = std::function<HttpResponse(const std::string& path)>;

  explicit HuggingFaceHub(GetFn get = &HuggingFaceHubTransport::Get);

  // `body` has "source_repo" (owner/name) and can have "source_revision"
  // (default "main"). The answer has "found", "gated", "private", "sha", the
  // "files" and the "variants": the GGUF files by quantization. "download" of
  // a repository that was found, and of each variant, is a body for
  // models.download.
  ServiceResult Inspect(const nlohmann::json& body) const;

 private:
  HttpResponse Read(const std::string& repo, const std::string& revision) const;
  static bool IsRepository(const std::string& value);
  static bool IsRevision(const std::string& value);
  static nlohmann::json Files(const nlohmann::json& repository);
  static nlohmann::json Variants(const nlohmann::json& files);
  // The label of a GGUF file name, for example Q4_K_M or BF16.
  static std::string Quantization(const std::string& file_name);

  GetFn get_;
};

}  // namespace naim::controller
