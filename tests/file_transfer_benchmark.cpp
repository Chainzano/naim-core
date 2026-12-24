// Explicit opt-in LAN transport benchmark. Fixture grants authorize only
// generated payloads under a dedicated benchmark storage root. No user keys.
#include "naim/host/peer/batch_encoding.h"
#include "naim/host/peer/hostd_peer_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/storage/file_batch.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <thread>

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
std::string Payload(std::size_t i) {
  const auto seed =
      naim::ComputeSha256Hex("naim-transfer-fixture-" + std::to_string(i));
  std::string out;
  while (out.size() < 4096)
    out += seed;
  return out;
}
std::string Path(const std::string &mode, std::size_t i) {
  static const auto root = "training/artifacts/v2/" +
                           naim::ComputeSha256Hex("naim-transfer-fixture") + "/payload/";
  return root + mode + "/" + std::to_string(i);
}
std::vector<naim::storage::BatchFile>
Files(const fs::path &root, std::size_t begin, std::size_t end) {
  std::vector<naim::storage::BatchFile> files;
  for (auto i = begin; i < end; ++i)
    files.push_back({root / std::to_string(i), Path("batch", i),
                     naim::ComputeSha256Hex(Payload(i)), 4096});
  return files;
}
size_t Write(char *data, size_t size, size_t count, void *target) {
  static_cast<std::string *>(target)->append(data, size * count);
  return size * count;
}
Json Post(const std::string &endpoint, const std::string &path,
          const std::string &body,
          const std::vector<std::string> &headers = {}) {
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                           curl_easy_cleanup);
  if (!curl)
    throw std::runtime_error("Cannot create the benchmark HTTP client.");
  curl_slist *list = nullptr;
  for (const auto &header : headers)
    list = curl_slist_append(list, header.c_str());
  list = curl_slist_append(list, "Expect:");
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> cleanup(
      list, curl_slist_free_all);
  const auto url = endpoint + "/peer/v1/files/" + path;
  std::string response;
  curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
  curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.data());
  curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE,
                   static_cast<curl_off_t>(body.size()));
  curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, list);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, Write);
  curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
  curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 10L);
  curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, 900L);
  const auto result = curl_easy_perform(curl.get());
  long status = 0;
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
  if (result != CURLE_OK || status != 200)
    throw std::runtime_error("The benchmark peer rejected a transfer: HTTP " +
                             std::to_string(status) + " " +
                             response.substr(0, 180));
  return Json::parse(response);
}
} // namespace
int main(int argc, char **argv) {
  try {
    if (argc != 3)
      throw std::runtime_error(
          "Usage: naim-transfer-benchmark server|client private-config.json");
    std::ifstream input(argv[2]);
    Json config;
    input >> config;
    const fs::path root = config.at("root");
    const auto count = config.value("files", 10000U);
    if (!root.is_absolute() ||
        root.filename().string().find("batch-benchmark-") != 0 ||
        count != 10000)
      throw std::runtime_error("Use a dedicated batch-benchmark-* directory "
                               "and exactly 10000 fixture files.");
    fs::create_directories(root);
    const auto token = config.at("fixture_token").get<std::string>();
    if (std::string(argv[1]) == "server") {
      setenv("NAIM_HOSTD_PEER_PORT",
             config.at("port").get<std::string>().c_str(), 1);
      setenv("NAIM_HOSTD_DISCOVERY_PORT",
             config.at("discovery_port").get<std::string>().c_str(), 1);
      setenv("NAIM_HOSTD_PEER_BIND_ADDRESS",
             config.at("bind").get<std::string>().c_str(), 1);
      setenv("NAIM_HOSTD_PEER_ADVERTISE_ADDRESS",
             config.at("bind").get<std::string>().c_str(), 1);
      setenv("NAIM_HOSTD_DISCOVERY_MODE", "off", 1);
      setenv("NAIM_HOSTD_DISCOVERY_PEERS", "127.0.0.1", 1);
      naim::hostd::NaimNodeConfig options;
      options.node_name = "transfer-benchmark-fixture";
      options.controller_url = "http://127.0.0.1:1";
      options.storage_root = (root / "storage").string();
      options.state_root = root / "state";
      fs::create_directories(options.storage_root);
      naim::hostd::HostdPeerService server(options);
      for (std::size_t i = 0; i < count; ++i)
        server.AuthorizeUploadForTesting(
            token + ":single:" + std::to_string(i), Path("single", i),
            naim::ComputeSha256Hex(Payload(i)), 4096);
      for (std::size_t begin = 0; begin < count; begin += 4096) {
        const auto manifest = naim::storage::BatchManifest(
            Files({}, begin, std::min<std::size_t>(count, begin + 4096)));
        server.AuthorizeUploadForTesting(
            token + ":batch:" + std::to_string(begin), "training/artifacts",
            naim::ComputeSha256Hex(manifest.dump()), manifest.dump().size(),
            "batch-v1");
      }
      server.Start();
      std::cout << "ready\n" << std::flush;
      const auto deadline =
          std::chrono::steady_clock::now() + std::chrono::hours(1);
      while (!fs::exists(root / "stop") &&
             std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      server.Stop();
      return 0;
    }
    if (std::string(argv[1]) != "client")
      throw std::runtime_error("Choose server or client.");
    curl_global_init(CURL_GLOBAL_DEFAULT);
    const auto endpoint = config.at("endpoint").get<std::string>();
    const auto sources = root / "source";
    fs::create_directories(sources);
    for (std::size_t i = 0; i < count; ++i) {
      std::ofstream out(sources / std::to_string(i));
      out << Payload(i);
    }
    const auto measure = [](auto task) {
      const auto start = std::chrono::steady_clock::now();
      task();
      return std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                           start)
          .count();
    };
    // A WAN run can measure batches alone without 30,000 single-file requests.
    const bool batch_only = config.value("batch_only", false);
    const auto old_seconds = batch_only ? 0.0 : measure([&] {
      for (std::size_t i = 0; i < count; ++i) {
        const auto ticket = token + ":single:" + std::to_string(i);
        Post(endpoint, "upload-start", Json{{"ticket_id", ticket}}.dump());
        Post(endpoint, "upload-chunk", Payload(i),
             {"X-Naim-Ticket-Id: " + ticket, "X-Naim-Offset: 0"});
        if (Post(endpoint, "upload-complete",
                 Json{{"ticket_id", ticket}}.dump())
                .at("status") != "completed")
          throw std::runtime_error("A fixture file was not completed.");
      }
    });
    std::atomic<std::uintmax_t> archive_bytes{0}, wire_bytes{0};
    const bool allow_compression = config.value("compression", true);
    const auto batch = [&](bool repeated) {
      std::vector<std::future<void>> tasks;
      for (std::size_t begin = 0; begin < count; begin += 4096) {
        if (tasks.size() == 2) {
          tasks.front().get();
          tasks.erase(tasks.begin());
        }
        tasks.push_back(std::async(std::launch::async, [&, begin] {
          auto files =
              Files(sources, begin, std::min<std::size_t>(count, begin + 4096));
          const auto manifest = naim::storage::BatchManifest(files);
          const auto ticket = token + ":batch:" + std::to_string(begin);
          const auto start =
              Post(endpoint, "batch-start",
                   Json{{"ticket_id", ticket}, {"manifest", manifest}}.dump());
          if (repeated) {
            if (start.at("status") != "already_exists" ||
                !start.at("missing").empty())
              throw std::runtime_error(
                  "The repeat benchmark sent payload again.");
          } else {
            if (start.at("missing").size() != files.size())
              throw std::runtime_error(
                  "The cold benchmark unexpectedly reused content.");
            const auto archive =
                root / ("batch-" + std::to_string(begin) + ".tar");
            naim::storage::WriteBatchArchive(files, archive);
            std::ifstream data(archive, std::ios::binary);
            std::vector<char> buffer(4 * 1024 * 1024);
            std::uintmax_t offset = 0;
            while (data.good()) {
              data.read(buffer.data(), buffer.size());
              const auto n = data.gcount();
              if (!n)
                break;
              const bool compress = allow_compression &&
                                    start.value("chunk_encoding", "") == "zstd";
              const auto size = static_cast<std::size_t>(n);
              auto encoded = compress ? naim::hostd::CompressBatchChunk({buffer.data(), size})
                                      : std::nullopt;
              std::vector<std::string> headers{"X-Naim-Ticket-Id: " + ticket,
                                                "X-Naim-Offset: " + std::to_string(offset)};
              if (encoded)
                headers.emplace_back("X-Naim-Chunk-Encoding: zstd");
              const auto body = encoded ? std::move(*encoded) : std::string(buffer.data(), size);
              archive_bytes += size;
              wire_bytes += body.size();
              const auto next = Post(endpoint, "batch-chunk", body, headers);
              offset += n;
              if (next.at("next_offset") != offset)
                throw std::runtime_error("A benchmark offset changed.");
              if (begin == 0 && offset == buffer.size()) {
                const auto resumed = Post(
                    endpoint, "batch-start",
                    Json{{"ticket_id", ticket}, {"manifest", manifest}}.dump());
                if (resumed.at("next_offset") != offset)
                  throw std::runtime_error(
                      "The peer lost a retained batch offset.");
              }
            }
            fs::remove(archive);
          }
          if (Post(endpoint, "batch-complete",
                   Json{{"ticket_id", ticket}}.dump())
                  .at("status") != "completed")
            throw std::runtime_error("A fixture batch was not completed.");
        }));
      }
      for (auto &task : tasks)
        task.get();
    };
    const auto batch_seconds = measure([&] { batch(false); });
    const auto repeat_seconds = measure([&] { batch(true); });
    Json result{{"files", count},
                {"payload_bytes", count * 4096ULL},
                {"channels", 2},
                {"archive_bytes", archive_bytes.load()},
                {"chunk_body_bytes", wire_bytes.load()},
                {"batch_seconds", batch_seconds},
                {"repeat_seconds", repeat_seconds},
                {"scope", "Peer transport with pre-authorized fixture grants. "
                          "Excludes controller ticket latency."}};
    if (!batch_only) {
      result["single_seconds"] = old_seconds;
      result["speedup"] = old_seconds / batch_seconds;
    }
    std::ofstream(root / "result.json") << result.dump(2);
    std::cout << result.dump() << '\n';
    return batch_only || old_seconds / batch_seconds >= 5 ? 0 : 2;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
