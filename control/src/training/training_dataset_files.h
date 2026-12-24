#pragma once
#include <filesystem>
#include <fstream>
#include <functional>
#include <stdexcept>
#include <vector>

namespace naim::controller {
struct DatasetPathError : std::invalid_argument {
  using std::invalid_argument::invalid_argument;
};
struct DatasetPathPolicyError : DatasetPathError {
  using DatasetPathError::DatasetPathError;
};
struct LocalDataset {
  bool directory = false;
  std::uintmax_t bytes = 0;
  std::ifstream input;
  std::vector<std::filesystem::path> children;
};
enum class DatasetUse { Inspect, Prepare };

bool ValidRunId(const std::string &id);
LocalDataset OpenDataset(const std::filesystem::path &root,
                         const std::filesystem::path &source, DatasetUse use);
void PublishDataset(const std::filesystem::path &root, const std::string &name,
                    const std::function<bool(std::ostream &)> &write_rows);
}  // namespace naim::controller
