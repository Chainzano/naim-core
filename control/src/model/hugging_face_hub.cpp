#include "naim/control/model/hugging_face_hub.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <map>
#include <regex>
#include <stdexcept>
#include <utility>
#include <vector>

#include "naim/control/model/hugging_face_download.h"

namespace naim::controller {
namespace {

using nlohmann::json;

constexpr const char* kModels = "/api/models/";
constexpr std::size_t kMaxRepository = 193;
constexpr std::size_t kMaxRevision = 200;
// std::regex uses the stack for each character.
constexpr std::size_t kMaxFileName = 1024;

}  // namespace

HuggingFaceHub::HuggingFaceHub(GetFn get) : get_(std::move(get)) {}

ServiceResult HuggingFaceHub::Inspect(const json& body) const {
  const auto refuse = [](const std::string& message) {
    return ServiceResult{ServiceOutcome::InvalidRequest,
                         {{"status", "bad_request"}, {"message", message}}};
  };
  const auto text = [&](const char* field, const std::string& fallback) {
    if (!body.is_object() || !body.contains(field)) {
      return fallback;
    }
    return body.at(field).is_string() ? body.at(field).get<std::string>() : std::string{};
  };
  const auto repo = text("source_repo", "");
  const auto revision = text("source_revision", "main");
  if (!IsRepository(repo)) {
    return refuse("source_repo must be a Hugging Face repository, owner/name");
  }
  if (!IsRevision(revision)) {
    return refuse("source_revision must be a branch, a tag or a commit");
  }
  json result{{"status", "ok"},
              {"source_repo", repo},
              {"source_revision", revision},
              {"found", false},
              {"gated", false},
              {"private", false},
              {"sha", ""},
              {"files", json::array()},
              {"variants", json::array()}};
  try {
    const auto answer = Read(repo, revision);
    // The Hub gives 401 for a repository that does not exist or is private.
    if (answer.status_code == 401 || answer.status_code == 404) {
      return {ServiceOutcome::Ok, result};
    }
    if (answer.status_code != 200) {
      throw std::runtime_error("Hugging Face answered " + std::to_string(answer.status_code));
    }
    const auto repository = json::parse(answer.body, nullptr, false);
    if (!repository.is_object()) {
      throw std::runtime_error("Hugging Face did not answer with a repository");
    }
    result["found"] = true;
    // "auto" or "manual" for a gated repository.
    const auto gated = repository.value("gated", json(false));
    if (gated.is_string() || gated.is_boolean()) {
      result["gated"] = gated;
    }
    result["private"] = repository.value("private", json(false)) == true;
    const auto sha = repository.value("sha", json(""));
    if (sha.is_string()) {
      result["sha"] = sha;
    }
    result["files"] = Files(repository);
    const HuggingFaceDownload download(repo, revision);
    result["download"] = download.Repository();
    result["variants"] = Variants(result.at("files"));
    for (auto& variant : result["variants"]) {
      variant["download"] = download.Variant(
          variant.at("quantization").get<std::string>(),
          variant.at("files").get<std::vector<std::string>>());
    }
  } catch (const std::exception& error) {
    // A status of 500 or more hides the reason from the operator.
    return {ServiceOutcome::Conflict,
            {{"status", "huggingface_unavailable"}, {"message", error.what()}}};
  }
  return {ServiceOutcome::Ok, result};
}

HttpResponse HuggingFaceHub::Read(const std::string& repo, const std::string& revision) const {
  auto path = kModels + repo;
  if (revision != "main") {
    path += "/revision/" + HuggingFaceHubTransport::Encode(revision);
  }
  const auto answer = get_(path + "?blobs=true");
  // The Hub redirects the old name of a repository to its new name.
  const auto location = answer.headers.find("location");
  const bool renamed = answer.status_code >= 300 && answer.status_code < 400 &&
                       location != answer.headers.end() && location->second.starts_with(kModels);
  return renamed ? get_(location->second) : answer;
}

bool HuggingFaceHub::IsRepository(const std::string& value) {
  static const std::regex pattern(
      R"([A-Za-z0-9_][A-Za-z0-9_.-]{0,95}/[A-Za-z0-9_][A-Za-z0-9_.-]{0,95})");
  return value.size() <= kMaxRepository && std::regex_match(value, pattern);
}

bool HuggingFaceHub::IsRevision(const std::string& value) {
  return !value.empty() && value.size() <= kMaxRevision && value != "." && value != ".." &&
         std::ranges::none_of(value, [](unsigned char letter) { return std::iscntrl(letter); });
}

json HuggingFaceHub::Files(const json& repository) {
  json files = json::array();
  const auto siblings = repository.value("siblings", json::array());
  for (const auto& sibling : siblings) {
    const auto name = sibling.is_object() ? sibling.value("rfilename", json()) : json();
    if (!name.is_string()) {
      continue;
    }
    const auto size = sibling.value("size", json());
    files.push_back({{"path", name}, {"size_bytes", size.is_number_unsigned() ? size : json(0)}});
  }
  return files;
}

json HuggingFaceHub::Variants(const json& files) {
  static const std::regex part(R"(-\d{5}-of-\d{5}(?=\.gguf$))", std::regex::icase);
  static const std::regex projector("mmproj", std::regex::icase);
  static const std::regex gguf(R"(\.gguf$)", std::regex::icase);
  const auto lower = [](std::string value) {
    std::ranges::transform(value, value.begin(),
                           [](unsigned char letter) { return std::tolower(letter); });
    return value;
  };
  // The parts of a split file have one name without the part number.
  std::map<std::pair<std::string, std::string>, json> variants;
  for (const auto& file : files) {
    const auto path = file.at("path").get<std::string>();
    if (path.size() > kMaxFileName || !std::regex_search(path, gguf) ||
        std::regex_search(path, projector)) {
      continue;
    }
    const auto name = std::regex_replace(path, part, "");
    const auto quantization = Quantization(name);
    auto& variant = variants[{lower(quantization), name}];
    if (variant.is_null()) {
      variant = {{"name", name},
                 {"quantization", quantization},
                 {"files", json::array()},
                 {"size_bytes", std::uint64_t{0}}};
    }
    variant["files"].push_back(path);
    variant["size_bytes"] = variant.at("size_bytes").get<std::uint64_t>() +
                            file.at("size_bytes").get<std::uint64_t>();
  }
  json result = json::array();
  for (auto& [key, variant] : variants) {
    result.push_back(std::move(variant));
  }
  return result;
}

std::string HuggingFaceHub::Quantization(const std::string& file_name) {
  // The limits of the parts keep the search linear for each file name.
  static const std::regex label(
      R"([-_.](I?Q\d{1,2}(?:_[A-Z0-9]{1,8}){0,4}|BF16|F16|F32)\.gguf$)", std::regex::icase);
  const auto base = file_name.substr(file_name.rfind('/') + 1);
  std::smatch match;
  if (!std::regex_search(base, match, label)) {
    return base.substr(0, base.size() - std::string(".gguf").size());
  }
  auto result = match[1].str();
  std::ranges::transform(result, result.begin(),
                         [](unsigned char letter) { return std::toupper(letter); });
  return result;
}

}  // namespace naim::controller
