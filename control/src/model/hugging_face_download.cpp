#include "naim/control/model/hugging_face_download.h"

#include <format>
#include <sstream>
#include <string_view>
#include <utility>

namespace naim::controller {

using nlohmann::json;

HuggingFaceDownload::HuggingFaceDownload(std::string repository, std::string revision)
    : repository_(std::move(repository)), revision_(std::move(revision)) {}

json HuggingFaceDownload::Repository() const {
  return {{"source_type", "huggingface_repo"},
          {"source_repo", repository_},
          {"source_revision", revision_},
          {"format", "model-directory"},
          {"model_id", ModelId(repository_)},
          {"target_subdir", repository_}};
}

json HuggingFaceDownload::Variant(const std::string& quantization,
                                  const std::vector<std::string>& files) const {
  json urls = json::array();
  for (const auto& file : files) {
    urls.push_back(FileUrl(file));
  }
  return {{"source_urls", std::move(urls)},
          {"format", "gguf"},
          {"model_id", ModelId(repository_) + "-" + quantization},
          {"target_subdir", repository_ + "/" + quantization}};
}

std::string HuggingFaceDownload::ModelId(const std::string& repository) {
  return repository.substr(repository.find('/') + 1);
}

std::string HuggingFaceDownload::FileUrl(const std::string& file) const {
  auto url = "https://huggingface.co/" + repository_ + "/resolve/" + Encode(revision_);
  std::istringstream parts(file);
  for (std::string part; std::getline(parts, part, '/');) {
    url += "/" + Encode(part);
  }
  return url;
}

std::string HuggingFaceDownload::Encode(const std::string& text) {
  std::string encoded;
  for (const unsigned char letter : text) {
    const bool plain = (letter >= 'a' && letter <= 'z') || (letter >= 'A' && letter <= 'Z') ||
                       (letter >= '0' && letter <= '9') ||
                       std::string_view("-_.~!'()*").contains(static_cast<char>(letter));
    encoded += plain ? std::string(1, static_cast<char>(letter)) : std::format("%{:02X}", letter);
  }
  return encoded;
}

}  // namespace naim::controller
