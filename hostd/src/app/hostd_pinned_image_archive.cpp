#include "naim/host/app/hostd_pinned_image_archive.h"

#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <stdexcept>
#include <utility>

#include <archive.h>
#include <archive_entry.h>
#include <nlohmann/json.hpp>
#include <sodium.h>

#include "naim/runtime/peer_image_policy.h"

namespace naim::hostd {
namespace {

using Json = nlohmann::json;
using Reader = std::unique_ptr<archive, decltype(&archive_read_free)>;
using Writer = std::unique_ptr<archive, decltype(&archive_write_free)>;
constexpr std::size_t kBlockBytes = 1024U * 1024U;
constexpr std::size_t kMaxMetadataBytes = 16U * kBlockBytes;

void Require(const bool ok, const char* message) {
  if (!ok) throw std::runtime_error(message);
}

Reader OpenArchive(const std::filesystem::path& path) {
  Reader input(archive_read_new(), archive_read_free);
  Require(input != nullptr, "could not allocate the image archive reader");
  Require(archive_read_support_format_tar(input.get()) == ARCHIVE_OK &&
              archive_read_open_filename(input.get(), path.string().c_str(), kBlockBytes) == ARCHIVE_OK,
          "could not open the staged tar archive");
  return input;
}

template <typename Visit>
void VisitEntries(const std::filesystem::path& path, const Visit& visit) {
  auto input = OpenArchive(path);
  archive_entry* entry = nullptr;
  for (int status; (status = archive_read_next_header(input.get(), &entry)) != ARCHIVE_EOF;) {
    Require(status == ARCHIVE_OK, "invalid staged tar entry");
    const char* raw_name = archive_entry_pathname(entry);
    Require(raw_name != nullptr, "tar entry has no name");
    std::string_view name(raw_name);
    while (name.starts_with("./")) name.remove_prefix(2);
    visit(input.get(), entry, std::string(name));
  }
}

bool IsImageEntry(std::string_view name) {
  while (!name.empty()) {
    const auto slash = name.find('/');
    const auto component = name.substr(0, slash);
    if (component.empty() || component == "." || component == ".." ||
        component.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") !=
            std::string_view::npos) {
      return false;
    }
    if (slash == std::string_view::npos) return true;
    name.remove_prefix(slash + 1);
  }
  return false;
}

void CheckFile(archive_entry* entry) {
  Require(archive_entry_filetype(entry) == AE_IFREG && archive_entry_size_is_set(entry) &&
              archive_entry_size(entry) >= 0 && archive_entry_symlink(entry) == nullptr &&
              archive_entry_hardlink(entry) == nullptr && archive_entry_sparse_count(entry) == 0,
          "invalid image archive file");
}

Json ParseMetadata(const std::string& content) {
  std::map<int, std::set<std::string>> keys;
  const auto unique_keys = [&](const int depth, const Json::parse_event_t event, Json& value) {
    Require(depth <= 64, "image metadata nesting is too deep");
    if (event == Json::parse_event_t::object_start) keys[depth + 1].clear();
    if (event == Json::parse_event_t::key) {
      Require(keys[depth].insert(value.get<std::string>()).second, "duplicate image metadata key");
    }
    return true;
  };
  return Json::parse(content, unique_keys);
}

Json ReadMetadata(const std::filesystem::path& path, const std::string& name) {
  std::string content;
  bool found = false;
  VisitEntries(path, [&](archive* input, archive_entry* entry, const std::string& entry_name) {
    if (entry_name != name) return;
    Require(!found, "duplicate image archive file");
    found = true;
    CheckFile(entry);
    const auto size = archive_entry_size(entry);
    Require(size > 0 && static_cast<std::uintmax_t>(size) <= kMaxMetadataBytes,
            "invalid image metadata size");
    content.resize(static_cast<std::size_t>(size));
    std::size_t offset = 0;
    while (offset < content.size()) {
      const auto count = archive_read_data(input, content.data() + offset, content.size() - offset);
      Require(count > 0, "could not read image metadata");
      offset += static_cast<std::size_t>(count);
    }
  });
  Require(found, "image metadata is missing");
  return ParseMetadata(content);
}

struct LayerInput {
  archive* image;
  std::string bytes = std::string(kBlockBytes, '\0');
};

la_ssize_t ReadLayer(archive*, void* context, const void** bytes) {
  auto& layer = *static_cast<LayerInput*>(context);
  *bytes = layer.bytes.data();
  return archive_read_data(layer.image, layer.bytes.data(), layer.bytes.size());
}

std::string LayerId(archive* input) {
  LayerInput context{input};
  Reader layer(archive_read_new(), archive_read_free);
  Require(layer != nullptr, "could not allocate the image layer reader");
  // Docker exports both plain and compressed layer tar files.
  archive_read_support_filter_gzip(layer.get());
  archive_read_support_filter_zstd(layer.get());
  Require(archive_read_support_format_raw(layer.get()) == ARCHIVE_OK &&
              archive_read_open(layer.get(), &context, nullptr, ReadLayer, nullptr) == ARCHIVE_OK,
          "could not open image layer");
  archive_entry* entry = nullptr;
  Require(archive_read_next_header(layer.get(), &entry) == ARCHIVE_OK,
          "could not read image layer");

  crypto_hash_sha256_state hash{};
  crypto_hash_sha256_init(&hash);
  std::string bytes(kBlockBytes, '\0');
  la_ssize_t count;
  while ((count = archive_read_data(layer.get(), bytes.data(), bytes.size())) > 0) {
    crypto_hash_sha256_update(&hash, reinterpret_cast<const unsigned char*>(bytes.data()),
                              static_cast<std::size_t>(count));
  }
  Require(count == 0 && archive_read_next_header(layer.get(), &entry) == ARCHIVE_EOF,
          "could not verify image layer");
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  std::array<char, crypto_hash_sha256_BYTES * 2 + 1> hex{};
  crypto_hash_sha256_final(&hash, digest.data());
  sodium_bin2hex(hex.data(), hex.size(), digest.data(), digest.size());
  return std::string("sha256:") + hex.data();
}

}  // namespace

PinnedImageArchive VerifyPinnedImageArchive(
    const std::filesystem::path& path, const std::string& image,
    const std::string& content_id, const std::string& runtime_pin) {
  const auto manifest = ReadMetadata(path, "manifest.json");
  Require(manifest.is_array() && manifest.size() == 1, "expected one pinned image manifest");
  const auto& item = manifest.front();
  Require(item.at("RepoTags") == Json::array({image}), "unexpected pinned image tag");
  const auto config_name = item.at("Config").get<std::string>();
  Require(config_name.ends_with(".json") || config_name.starts_with("blobs/sha256/"),
          "unexpected image configuration file");
  Require(config_name != "manifest.json" && config_name != "index.json" &&
              config_name != "repositories" && IsImageEntry(config_name),
          "invalid image configuration path");
  const auto config = ReadMetadata(path, config_name);
  const auto os = config.at("os").get<std::string>();
  const auto arch = config.at("architecture").get<std::string>();
  const auto platform_field = [](const std::string& value) {
    return !value.empty() && value.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") ==
                                 std::string::npos;
  };
  Require(platform_field(os) && platform_field(arch), "invalid image platform");
  const auto& rootfs = config.at("rootfs");
  const auto& diff_ids = rootfs.at("diff_ids");
  const auto& layers = item.at("Layers");
  Require(rootfs.at("type") == "layers" && diff_ids.is_array() && layers.is_array() &&
              layers.size() == diff_ids.size(),
          "invalid pinned image layer list");
  const auto actual_content = naim::PeerImagePolicy::ContentId(os + "/" + arch + " " + diff_ids.dump());
  Require(actual_content == content_id, "archive configuration differs from the layer pin");
  if (!runtime_pin.empty()) {
    const auto settings = config.value("config", Json::object());
    Require(naim::PeerImagePolicy::RuntimeId(actual_content, settings.dump()) == runtime_pin,
            "image configuration differs from the operator runtime pin");
  }

  std::map<std::string, std::string> expected_layers;
  std::set<std::string> entries{config_name};
  for (std::size_t index = 0; index < layers.size(); ++index) {
    const auto name = layers[index].get<std::string>();
    const auto id = diff_ids[index].get<std::string>();
    Require(id.size() == 71 && id.starts_with("sha256:") &&
                id.find_first_not_of("0123456789abcdef", 7) == std::string::npos,
            "invalid image layer checksum");
    Require(IsImageEntry(name) && name != config_name &&
                (name.starts_with("blobs/sha256/") || name.ends_with("/layer.tar")),
            "invalid image layer path");
    const auto [it, inserted] = expected_layers.emplace(name, id);
    Require(inserted || it->second == id, "conflicting image layer checksums");
    entries.insert(name);
  }
  VisitEntries(path, [&](archive* input, archive_entry* entry, const std::string& name) {
    const auto expected = expected_layers.find(name);
    if (expected == expected_layers.end()) return;
    CheckFile(entry);
    Require(LayerId(input) == expected->second, "image layer differs from the pinned configuration");
    // A second entry of the same name must be refused even if its data matches.
    expected->second.clear();
  });
  Require(std::all_of(expected_layers.begin(), expected_layers.end(),
                      [](const auto& layer) { return layer.second.empty(); }),
          "pinned image layer is missing");
  return {std::move(entries),
          Json::array({{{"Config", config_name}, {"RepoTags", {image}}, {"Layers", layers}}}).dump()};
}

void WritePinnedImageArchive(const std::filesystem::path& path,
                             const PinnedImageArchive& approved,
                             const std::function<bool(std::string_view)>& write) {
  auto send = write;
  Writer output(archive_write_new(), archive_write_free);
  Require(output != nullptr, "could not allocate the image archive writer");
  Require(archive_write_set_format_pax_restricted(output.get()) == ARCHIVE_OK &&
              archive_write_set_bytes_per_block(output.get(), kBlockBytes) == ARCHIVE_OK &&
              archive_write_set_bytes_in_last_block(output.get(), 512) == ARCHIVE_OK,
          "could not set the image archive format");
  const auto callback = [](archive*, void* destination, const void* data, std::size_t size)
                            -> la_ssize_t {
    const auto& send = *static_cast<const std::function<bool(std::string_view)>*>(destination);
    return send({static_cast<const char*>(data), size}) ? static_cast<la_ssize_t>(size) : -1;
  };
  Require(archive_write_open(output.get(), &send, nullptr, callback, nullptr) == ARCHIVE_OK,
          "could not open the image archive writer");
  const auto header = [&](const std::string& name, const la_int64_t size) {
    std::unique_ptr<archive_entry, decltype(&archive_entry_free)> clean(
        archive_entry_new(), archive_entry_free);
    Require(clean != nullptr, "could not allocate the image archive entry");
    archive_entry_set_pathname(clean.get(), name.c_str());
    archive_entry_set_size(clean.get(), size);
    archive_entry_set_filetype(clean.get(), AE_IFREG);
    archive_entry_set_perm(clean.get(), 0644);
    Require(archive_write_header(output.get(), clean.get()) == ARCHIVE_OK,
            "could not write image archive header");
  };
  std::string bytes(kBlockBytes, '\0');
  VisitEntries(path, [&](archive* input, archive_entry* entry, const std::string& name) {
    if (!approved.files.contains(name)) return;
    header(name, archive_entry_size(entry));
    la_ssize_t count;
    while ((count = archive_read_data(input, bytes.data(), bytes.size())) > 0) {
      Require(archive_write_data(output.get(), bytes.data(), static_cast<std::size_t>(count)) == count,
              "could not write image archive data");
    }
    Require(count == 0 && archive_write_finish_entry(output.get()) == ARCHIVE_OK,
            "could not finish image archive file");
  });
  header("manifest.json", static_cast<la_int64_t>(approved.manifest.size()));
  Require(archive_write_data(output.get(), approved.manifest.data(), approved.manifest.size()) ==
              static_cast<la_ssize_t>(approved.manifest.size()) &&
              archive_write_close(output.get()) == ARCHIVE_OK,
          "could not finish image archive");
}

}  // namespace naim::hostd
