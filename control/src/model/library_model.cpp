#include "naim/control/model/library_model.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <regex>
#include <stdexcept>
#include <utility>

#include "naim/control/model/model_quantization.h"

namespace naim::controller {
namespace {

std::string Lowercase(std::string value) {
  std::ranges::transform(value, value.begin(),
                         [](unsigned char letter) { return std::tolower(letter); });
  return value;
}

}  // namespace

using nlohmann::json;

LibraryModel::LibraryModel(json item) : item_(std::move(item)) {}

LibraryModel LibraryModel::Find(const json& items, const std::string& key) {
  for (const char* field : {"id", "path"}) {
    for (const auto& item : items) {
      if (item.contains(field) && item.at(field) == key) {
        return LibraryModel(item);
      }
    }
  }
  throw std::out_of_range("the model library has no model '" + key + "'");
}

std::string LibraryModel::Text(const char* field) const {
  return item_.contains(field) && item_.at(field).is_string() ? item_.at(field).get<std::string>()
                                                              : std::string{};
}

std::string LibraryModel::Path() const { return Text("path"); }

std::vector<std::string> LibraryModel::Paths() const {
  const auto paths = item_.value("paths", std::vector<std::string>{});
  return paths.empty() ? std::vector{Path()} : paths;
}

std::string LibraryModel::Name() const {
  const auto name = Text("name");
  return name.empty() ? Path() : name;
}

std::string LibraryModel::ServedName() const {
  auto name = Lowercase(std::filesystem::path(Name()).filename().string());
  std::ranges::replace_if(
      name, [](unsigned char letter) { return std::isspace(letter); }, '-');
  return name;
}

std::optional<std::string> LibraryModel::Node() const {
  const auto node = Text("node_name");
  return node.empty() ? std::nullopt : std::optional(node);
}

std::string LibraryModel::Format() const {
  const auto format = Lowercase(Text("format"));
  if (!format.empty()) {
    return format;
  }
  const bool gguf = std::ranges::any_of(
      Paths(), [](const std::string& path) { return Lowercase(path).ends_with(".gguf"); });
  return gguf ? "gguf" : "";
}

std::string LibraryModel::Quantization() const {
  const auto stored = Text("quantization");
  const auto names = SearchText();
  const std::string fp8(ModelQuantization::kVllmFp8Scale);
  if (ModelQuantization::IsVllmFp8Scale(stored)) {
    return fp8;
  }
  for (const bool from_names : {false, true}) {
    for (const auto known : ModelQuantization::kGguf) {
      // A plane takes a file with the complete precision as "base".
      if (known != ModelQuantization::kFullPrecision &&
          (from_names ? names.contains(Lowercase(std::string(known))) : stored == known)) {
        return std::string(known);
      }
    }
  }
  return names.contains(Lowercase(fp8)) ? fp8 : "base";
}

std::optional<std::string> LibraryModel::VoiceService() const {
  static const std::regex whisper_file(R"((^|/| )ggml-[^/ ]+\.bin( |$))");
  const auto format = Format();
  const auto names = SearchText();
  if (format == "whisper.cpp" || format == "whisper" || names.contains("whisper") ||
      std::regex_search(names, whisper_file)) {
    return kVoiceListener;
  }
  if (format == "tts/qwen3-tts" || format == "qwen3-tts" || names.contains("qwen3-tts") ||
      names.contains("text-to-speech")) {
    return kVoiceMaker;
  }
  return std::nullopt;
}

std::string LibraryModel::VoiceMountPath() const {
  return VoiceService() == kVoiceMaker
             ? "/models/qwen3-tts"
             : "/models/whisper/" + std::filesystem::path(Name()).filename().string();
}

std::string LibraryModel::SearchText() const {
  auto text = Text("name") + " " + Path();
  for (const auto& path : Paths()) {
    text += " " + path;
  }
  return Lowercase(text);
}

}  // namespace naim::controller
