#pragma once
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

namespace service_notifications {
struct Message {
  std::string subject, text, html;
};
class DeliveryError : public std::runtime_error {
public:
  DeliveryError(std::string code, bool permanent)
      : std::runtime_error(std::move(code)), permanent(permanent) {}
  bool permanent;
};
bool ValidAddress(const std::string &address);
Message Render(const std::string &product, const nlohmann::json &event);
void Send(const std::filesystem::path &config_file,
          const std::string &recipient, const std::string &delivery_id,
          const Message &message);
} // namespace service_notifications
