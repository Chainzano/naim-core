#include "naim/execution/process_output_log.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
void expect(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
template <class Error, class F> void rejects(F run) {
  bool rejected = false;
  try {
    run();
  } catch (const Error &) {
    rejected = true;
  }
  expect(rejected, "invalid log operation was accepted");
}
} // namespace

int main() {
  const auto root = std::filesystem::temp_directory_path() /
                    ("maglev-output-" + std::to_string(std::random_device{}()));
  expect(std::filesystem::create_directory(root),
         "temporary directory collision");
  try {
    rejects<std::invalid_argument>(
        [&] { naim::execution::ProcessOutputLog invalid(root / "invalid", 0); });
    {
      naim::execution::ProcessOutputLog log(root / "ring", 7);
      expect(log.Read(0, 10).bytes.empty(), "empty log was not empty");
      std::string expected;
      std::mt19937 random(4187);
      // Compare the disk ring to an unbounded reference over many wraps,
      // binary values, empty appends and writes larger than the ring.
      for (int write = 0; write < 300; ++write) {
        std::string bytes(random() % 23, '\0');
        for (auto &byte : bytes)
          byte = static_cast<char>(random() & 255);
        expected += bytes;
        log.Append(bytes);
        const auto first = expected.size() > 7 ? expected.size() - 7 : 0;
        expect(log.EndOffset() == expected.size() && log.FirstOffset() == first,
               "logical offsets do not match reference");
        // Every retained cursor and page size, plus both expired boundaries.
        // Old expired offsets have the same result; do not revisit the entire
        // discarded history after every append.
        std::vector<std::size_t> cursors{0};
        if (first > 0)
          cursors.push_back(first - 1);
        for (auto cursor = first; cursor <= expected.size(); ++cursor)
          cursors.push_back(cursor);
        std::sort(cursors.begin(), cursors.end());
        cursors.erase(std::unique(cursors.begin(), cursors.end()),
                      cursors.end());
        for (const auto cursor : cursors) {
          for (std::size_t limit = 0; limit < 11; ++limit) {
            const auto result = log.Read(cursor, limit);
            const auto start = std::max(cursor, first);
            const auto part = expected.substr(start, limit);
            expect(result.bytes == part && result.first_offset == first &&
                       result.end_offset == expected.size() &&
                       result.next_offset == start + part.size() &&
                       result.expired == (cursor < first),
                   "disk output or page metadata differs from reference");
          }
        }
      }
      rejects<std::invalid_argument>([&] { log.Read(log.EndOffset() + 1, 1); });
      expect(std::filesystem::file_size(root / "ring") <= 7,
             "retention exceeded disk bound");
    }
    {
      naim::execution::ProcessOutputLog log(root / "concurrent", 10000);
      std::thread a([&] {
        for (int i = 0; i < 500; ++i)
          log.Append("aaaa");
      });
      std::thread b([&] {
        for (int i = 0; i < 500; ++i)
          log.Append("bbbb");
      });
      a.join();
      b.join();
      const auto bytes = log.Read(0, 10000).bytes;
      expect(bytes.size() == 4000, "concurrent append lost bytes");
      for (std::size_t i = 0; i < bytes.size(); i += 4)
        expect(bytes.substr(i, 4) == "aaaa" || bytes.substr(i, 4) == "bbbb",
               "concurrent writes interleaved within an append");
    }
    std::filesystem::remove_all(root);
    std::cout
        << "process output reference, paging, bounds and concurrency: PASS\n";
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
}
