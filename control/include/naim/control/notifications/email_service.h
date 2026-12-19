#pragma once
#include <filesystem>
#include <functional>
#include <memory>
#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/control/settings/control_settings.h"

namespace naim::controller {
class EmailService {
public:
  using Sender = std::function<void(const std::string &, const std::string &,
                                    const nlohmann::json &)>;
  EmailService(const std::string &db_path, const MailSettings &mail,
               const PublicLinks &links);
  nlohmann::json Settings(int user_id) const;
  nlohmann::json Configure(int user_id, const nlohmann::json &input);
  nlohmann::json Catalog() const;
  nlohmann::json Deliveries(int user_id) const;
  nlohmann::json Test(int user_id);
  void Bootstrap();
  void Pump(const Sender &sender = {});

private:
  void Collect();
  std::filesystem::path CredentialsFile() const { return mail_.smtp_file; }

  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_;
  const MailSettings &mail_;
  const PublicLinks &links_;
};
} // namespace naim::controller
