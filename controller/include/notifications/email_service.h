#pragma once
#include <filesystem>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace naim::controller {
class EmailService {
public:
  using Sender = std::function<void(const std::string &, const std::string &,
                                    const nlohmann::json &)>;
  explicit EmailService(const std::string &db_path);
  nlohmann::json Settings(int user_id) const;
  nlohmann::json Configure(int user_id, const nlohmann::json &input);
  nlohmann::json Catalog() const;
  nlohmann::json Deliveries(int user_id) const;
  nlohmann::json Test(int user_id);
  void Bootstrap();
  void Pump(const Sender &sender = {});
  static std::filesystem::path CredentialsFile();

private:
  void Collect();
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_;
};
} // namespace naim::controller
