#include "naim/host/app/hostd_image_archive_filter.h"

#include <algorithm>
#include <utility>

#include <nlohmann/json.hpp>

namespace naim::hostd {
namespace {

constexpr std::size_t kRecordBytes = 512;
constexpr std::uintmax_t kMaxHeldBytes = 1024U * 1024U;
constexpr std::uintmax_t kMaxExtensionBytes = 64U * 1024U;

std::string FieldText(const std::string_view record, const std::size_t offset, const std::size_t size) {
  const std::string_view field = record.substr(offset, size);
  return std::string(field.substr(0, std::min(field.find('\0'), field.size())));
}

}  // namespace

HostdImageArchiveFilter::HostdImageArchiveFilter(std::string image) : image_(std::move(image)) {}

bool HostdImageArchiveFilter::Feed(const std::string_view data, std::string* out) {
  if (!error_.empty()) return false;
  std::size_t offset = 0;
  if (!pending_.empty()) {
    offset = std::min(kRecordBytes - pending_.size(), data.size());
    pending_.append(data.substr(0, offset));
    if (pending_.size() < kRecordBytes) return true;
    if (!Record(pending_, out)) return false;
    pending_.clear();
  }
  while (data.size() - offset >= kRecordBytes) {
    if (out == nullptr && entry_ == Entry::kData && record_bytes_left_ != 0) {
      const auto bytes = static_cast<std::size_t>(std::min<std::uintmax_t>(
          record_bytes_left_, (data.size() - offset) / kRecordBytes * kRecordBytes));
      record_bytes_left_ -= bytes;
      if (record_bytes_left_ == 0) entry_ = Entry::kNone;
      offset += bytes;
      continue;
    }
    if (!Record(data.substr(offset, kRecordBytes), out)) return false;
    offset += kRecordBytes;
  }
  pending_.assign(data.substr(offset));

  return true;
}

bool HostdImageArchiveFilter::Complete() const {
  return error_.empty() && pending_.empty() && record_bytes_left_ == 0 && held_.empty();
}

bool HostdImageArchiveFilter::Record(const std::string_view record, std::string* out) {
  if (record_bytes_left_ == 0) return Header(record, out);
  record_bytes_left_ -= kRecordBytes;
  // Name entries wait for their check; the other records pass at once.
  // Extension records also stay in held_ until ReadExtension.
  if (entry_ == Entry::kNames || entry_ == Entry::kExtension) held_.append(record);
  if (out != nullptr && entry_ != Entry::kNames) out->append(record);
  if (record_bytes_left_ != 0) return true;
  if (entry_ == Entry::kExtension) {
    ReadExtension();
  } else if (entry_ == Entry::kNames) {
    if (!CheckNames(entry_name_, held_.substr(kRecordBytes, entry_size_))) return false;
    if (out != nullptr) out->append(held_);
    held_.clear();
  }
  entry_ = Entry::kNone;
  return true;
}

bool HostdImageArchiveFilter::Header(const std::string_view record, std::string* out) {
  if (std::all_of(record.begin(), record.end(), [](char ch) { return ch == '\0'; })) {
    if (out != nullptr) out->append(record);
    return true;
  }
  std::uintmax_t size = 0;
  if ((static_cast<unsigned char>(record[124]) & 0x80U) != 0) {
    // Base-256 size: big-endian in the bytes after the marker byte.
    for (std::size_t index = 125; index < 136; ++index) {
      if (size > (UINTMAX_MAX >> 8)) return Refuse("tar entry size is too large");
      size = (size << 8) | static_cast<unsigned char>(record[index]);
    }
  } else {
    for (std::size_t index = 124; index < 136; ++index) {
      const char ch = record[index];
      if (ch == '\0' || ch == ' ') {
        continue;
      }
      if (ch < '0' || ch > '7') {
        return Refuse("tar entry size is not valid");
      } else {
        size = (size << 3) | static_cast<std::uintmax_t>(ch - '0');
      }
    }
  }
  const char type = record[156];
  std::string name = FieldText(record, 0, 100);
  if (record.substr(257, 5) == "ustar") {
    const std::string prefix = FieldText(record, 345, 155);
    if (!prefix.empty()) name = prefix + "/" + name;
  }
  const bool extension = type == 'x' || type == 'g' || type == 'L' || type == 'K';
  if (!extension) {
    if (!next_name_.empty()) name = next_name_;
    if (has_next_size_) size = next_size_;
    next_name_.clear();
    has_next_size_ = false;
  }
  while (name.starts_with("./")) name.erase(0, 2);
  if (size > UINTMAX_MAX - (kRecordBytes - 1)) return Refuse("tar entry size is too large");
  entry_size_ = size;
  record_bytes_left_ = (size + kRecordBytes - 1) / kRecordBytes * kRecordBytes;
  if (extension) {
    if (size > kMaxExtensionBytes) return Refuse("tar extension header is too large");
    entry_ = Entry::kExtension;
    extension_type_ = type;
    held_.assign(record);
    if (out != nullptr) out->append(record);
  } else if (name == "manifest.json" || name == "index.json" || name == "repositories") {
    if (size > kMaxHeldBytes) return Refuse(name + " is too large");
    entry_ = Entry::kNames;
    entry_name_ = name;
    held_.assign(record);
  } else {
    entry_ = Entry::kData;
    if (out != nullptr) out->append(record);
  }
  if (record_bytes_left_ == 0) {
    // An empty entry ends with its header.
    if (entry_ == Entry::kExtension) {
      ReadExtension();
    } else if (entry_ == Entry::kNames) {
      if (!CheckNames(entry_name_, std::string{})) return false;
      if (out != nullptr) out->append(held_);
      held_.clear();
    }
    entry_ = Entry::kNone;
  }
  return true;
}

void HostdImageArchiveFilter::ReadExtension() {
  const std::string data = held_.size() > kRecordBytes ? held_.substr(kRecordBytes, entry_size_)
                                                       : std::string{};
  held_.clear();
  if (extension_type_ == 'L') {
    next_name_ = data.substr(0, std::min(data.find('\0'), data.size()));
    return;
  }
  if (extension_type_ != 'x') return;
  // PAX records: "<length> <key>=<value>\n".
  std::size_t offset = 0;
  while (offset < data.size()) {
    const std::size_t space = data.find(' ', offset);
    if (space == std::string::npos) return;
    std::size_t length = 0;
    for (std::size_t index = offset; index < space; ++index) {
      if (data[index] < '0' || data[index] > '9') return;
      length = length * 10 + static_cast<std::size_t>(data[index] - '0');
    }
    if (length == 0 || offset + length > data.size()) return;
    const std::string field = data.substr(space + 1, offset + length - space - 2);
    const std::size_t equals = field.find('=');
    if (equals != std::string::npos) {
      const std::string key = field.substr(0, equals);
      const std::string value = field.substr(equals + 1);
      if (key == "path") {
        next_name_ = value;
      } else if (key == "size" && !value.empty() &&
                 std::all_of(value.begin(), value.end(), [](char ch) { return ch >= '0' && ch <= '9'; }) &&
                 value.size() < 20) {
        next_size_ = std::stoull(value);
        has_next_size_ = true;
      }
    }
    offset += length;
  }
}

bool HostdImageArchiveFilter::CheckNames(const std::string& name, const std::string& content) {
  const auto parsed = nlohmann::json::parse(content, nullptr, false);
  if (parsed.is_discarded()) return Refuse(name + " is not valid JSON");
  const auto check = [&](const nlohmann::json& value) {
    return value.is_string() && value.get<std::string>() == image_;
  };
  if (name == "manifest.json") {
    if (!parsed.is_array()) return Refuse("manifest.json is not a list");
    for (const auto& item : parsed) {
      if (!item.is_object() || !item.contains("RepoTags") || item.at("RepoTags").is_null()) continue;
      if (!item.at("RepoTags").is_array()) return Refuse("manifest.json has bad RepoTags");
      for (const auto& tag : item.at("RepoTags")) {
        if (!check(tag)) return Refuse("manifest.json names another image");
      }
    }
    return true;
  }
  if (name == "repositories") {
    if (!parsed.is_object()) return Refuse("repositories is not an object");
    for (const auto& [repository, tags] : parsed.items()) {
      if (!tags.is_object()) return Refuse("repositories has bad tags");
      for (const auto& [tag, _] : tags.items()) {
        if (!check(repository + ":" + tag)) return Refuse("repositories names another image");
      }
    }
    return true;
  }
  // index.json (OCI layout): containerd reads the image names from the
  // annotations of the manifests.
  if (!parsed.is_object()) return Refuse("index.json is not an object");
  const std::string tag = image_.substr(image_.rfind(':') + 1);
  if (parsed.contains("manifests") && parsed.at("manifests").is_array()) {
    for (const auto& manifest : parsed.at("manifests")) {
      if (!manifest.is_object() || !manifest.contains("annotations") ||
          !manifest.at("annotations").is_object()) {
        continue;
      }
      const auto& annotations = manifest.at("annotations");
      if (annotations.contains("io.containerd.image.name") &&
          !check(annotations.at("io.containerd.image.name"))) {
        return Refuse("index.json names another image");
      }
      if (annotations.contains("org.opencontainers.image.ref.name")) {
        const auto& ref = annotations.at("org.opencontainers.image.ref.name");
        if (!ref.is_string() || (ref.get<std::string>() != tag && ref.get<std::string>() != image_)) {
          return Refuse("index.json names another tag");
        }
      }
    }
  }
  return true;
}

bool HostdImageArchiveFilter::Refuse(std::string reason) {
  error_ = std::move(reason);
  return false;
}

}  // namespace naim::hostd
