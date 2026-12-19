#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::controller {

// The bodies of models.download for a Hugging Face repository: its model id,
// its folder in the model library and its source.
class HuggingFaceDownload final {
 public:
  // `repository` is owner/name.
  HuggingFaceDownload(std::string repository, std::string revision);

  nlohmann::json Repository() const;
  // Only the GGUF files of one quantization.
  nlohmann::json Variant(const std::string& quantization,
                         const std::vector<std::string>& files) const;

  // The name of the repository without its owner.
  static std::string ModelId(const std::string& repository);

 private:
  std::string FileUrl(const std::string& file) const;
  // Letters as in encodeURIComponent: the download takes the name of the file
  // from the address without a change.
  static std::string Encode(const std::string& text);

  std::string repository_;
  std::string revision_;
};

}  // namespace naim::controller
