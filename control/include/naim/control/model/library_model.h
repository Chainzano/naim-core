#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace naim::controller {

// What a plane needs to know about one item of models.list. An item that has
// no format, quantization or purpose gets it from the names of its files.
class LibraryModel final {
 public:
  // The services of a plane that use a voice model, as in features.
  static constexpr const char* kVoiceListener = "voice_listener";
  static constexpr const char* kVoiceMaker = "voice_maker";

  explicit LibraryModel(nlohmann::json item);

  // `key` is the id or the path of an item. Throws std::out_of_range.
  static LibraryModel Find(const nlohmann::json& items, const std::string& key);

  std::string Path() const;
  // All files. One path for a directory or a single file.
  std::vector<std::string> Paths() const;
  std::string Name() const;
  std::string ServedName() const;
  std::optional<std::string> Node() const;
  // In small letters. Empty if it is not known.
  std::string Format() const;
  std::string Quantization() const;
  // Empty for a model that is not for voice.
  std::optional<std::string> VoiceService() const;
  // The place of a voice model in its container.
  std::string VoiceMountPath() const;

 private:
  std::string Text(const char* field) const;
  // All names of the item in small letters.
  std::string SearchText() const;

  nlohmann::json item_;
};

}  // namespace naim::controller
