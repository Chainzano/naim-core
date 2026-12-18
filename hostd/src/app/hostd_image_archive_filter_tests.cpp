#include "naim/host/app/hostd_image_archive_filter.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace {

constexpr const char* kImage = "registry.example.org/naim/hostd:f4a823eae08ca3bd8ac650f48406352c0efca1bf-arm64";

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

#if !defined(_WIN32)
std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// Builds a tar of the files with the system tar in the given format.
std::string BuildArchive(
    const std::filesystem::path& root,
    const std::string& format,
    const std::vector<std::pair<std::string, std::string>>& files) {
  const auto directory = root / format;
  std::filesystem::create_directories(directory);
  std::string names;
  for (const auto& [name, content] : files) {
    std::filesystem::create_directories((directory / name).parent_path());
    std::ofstream(directory / name, std::ios::binary) << content;
    names += " '" + name + "'";
  }
  const auto archive = root / (format + ".tar");
  const std::string command = "tar --format=" + format + " -C '" + directory.string() +
                              "' -cf '" + archive.string() + "'" + names;
  Expect(std::system(command.c_str()) == 0, "tar failed: " + command);
  std::filesystem::remove_all(directory);
  return ReadFile(archive);
}

// Feeds the archive in blocks of the given size.
bool Filter(const std::string& archive, std::size_t block, std::string* out, std::string* error) {
  naim::hostd::HostdImageArchiveFilter filter(kImage);
  for (std::size_t offset = 0; offset < archive.size(); offset += block) {
    if (!filter.Feed(std::string_view(archive).substr(offset, block), out)) {
      *error = filter.error();
      return false;
    }
  }
  return filter.Complete();
}

std::string Manifest(const std::string& tags) {
  return "[{\"Config\":\"blobs/sha256/c\",\"RepoTags\":[" + tags +
         "],\"Layers\":[\"blobs/sha256/l\"]}]";
}

void TestArchives(const std::filesystem::path& root) {
  const std::string tag = "f4a823eae08ca3bd8ac650f48406352c0efca1bf-arm64";
  const std::string good_index =
      "{\"schemaVersion\":2,\"manifests\":[{\"digest\":\"sha256:m\",\"annotations\":{"
      "\"io.containerd.image.name\":\"" + std::string(kImage) +
      "\",\"org.opencontainers.image.ref.name\":\"" + tag + "\"}}]}";
  const std::string layer(70000, 'x');
  const std::string long_name = "blobs/sha256/" + std::string(120, 'a');
  for (const std::string format : {"ustar", "pax", "gnu"}) {
    const std::string archive = BuildArchive(
        root, format,
        {{"blobs/sha256/l", layer},
         {format == "ustar" ? "blobs/sha256/m" : long_name, "{}"},
         {"index.json", good_index},
         {"manifest.json", Manifest("\"" + std::string(kImage) + "\"")},
         {"oci-layout", "{\"imageLayoutVersion\":\"1.0.0\"}"},
         {"repositories", "{\"registry.example.org/naim/hostd\":{\"" + tag + "\":\"l\"}}"}});
    for (const std::size_t block : {std::size_t{1}, std::size_t{7}, std::size_t{512},
                                    std::size_t{1024U * 1024U}}) {
      std::string out;
      std::string error;
      Expect(Filter(archive, block, &out, &error) && out == archive,
             format + " archive of the image did not pass unchanged in blocks of " +
                 std::to_string(block) + ": " + error);
    }
    std::string out;
    std::string error;
    // Cut in the data of the first entry.
    Expect(!Filter(archive.substr(0, 512 * 2 + 30000), 4096, &out, &error) && error.empty(),
           format + " cut archive was complete");
  }

  const auto refused = [&](const std::string& name, const std::string& content,
                           const std::string& expected_error) {
    const std::string archive = BuildArchive(
        root, "pax", {{"blobs/sha256/l", layer}, {name, content}});
    std::string out;
    std::string error;
    Expect(!Filter(archive, 4096, &out, &error) &&
               error.find(expected_error) != std::string::npos &&
               out.find(content) == std::string::npos,
           name + " with another image passed: " + error);
  };
  refused("manifest.json",
          Manifest("\"" + std::string(kImage) + "\",\"registry.example.org/naim/controller:abcdef0\""),
          "manifest.json names another image");
  refused("repositories", "{\"docker.io/library/ubuntu\":{\"latest\":\"l\"}}",
          "repositories names another image");
  refused("index.json",
          "{\"manifests\":[{\"annotations\":{\"io.containerd.image.name\":\"ubuntu:latest\"}}]}",
          "index.json names another image");
  refused("index.json",
          "{\"manifests\":[{\"annotations\":{\"org.opencontainers.image.ref.name\":\"latest\"}}]}",
          "index.json names another tag");
  refused("./manifest.json", "not json", "manifest.json is not valid JSON");
}
#endif

}  // namespace

int hostd_image_archive_filter_tests() {
#if !defined(_WIN32)
  std::string directory_template =
      (std::filesystem::temp_directory_path() / "naim-archive-filter-XXXXXX").string();
  Expect(mkdtemp(directory_template.data()) != nullptr, "mkdtemp failed");
  const std::filesystem::path root(directory_template);
  try {
    TestArchives(root);
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  std::cout << "ok: hostd-image-archive-filter\n";
#else
  std::cout << "ok: hostd-image-archive-filter-skipped-on-windows\n";
#endif
  return 0;
}
