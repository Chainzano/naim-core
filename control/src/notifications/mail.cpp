#include "naim/control/notifications/mail.hpp"
#include <algorithm>
#include <ctime>
#include <curl/curl.h>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <openssl/evp.h>
#include <regex>
#include <sstream>

namespace service_notifications {
namespace {
std::string Clean(std::string value, std::size_t limit = 2048) {
  value = std::regex_replace(
      value, std::regex(R"((https?://|www\.)[^\s<>]+)", std::regex::icase),
      "[address omitted]");
  value = std::regex_replace(
      value,
      std::regex(
          R"((password|passwd|token|secret|authorization|api[_-]?key)\s*[:=]\s*[^\s,;]+)",
          std::regex::icase),
      "$1=[redacted]");
  value.erase(std::remove_if(value.begin(), value.end(),
                             [](unsigned char c) {
                               return c < 32 && c != '\n' && c != '\t';
                             }),
              value.end());
  if (value.size() > limit) {
    std::size_t end = limit;
    while (end && (static_cast<unsigned char>(value[end]) & 0xc0) == 0x80)
      --end;
    value.resize(end);
    value += "...";
  }
  return value;
}
std::string Escape(const std::string &value) {
  std::string result;
  for (char c : value) {
    if (c == '&')
      result += "&amp;";
    else if (c == '<')
      result += "&lt;";
    else if (c == '>')
      result += "&gt;";
    else if (c == '"')
      result += "&quot;";
    else if (c == '\'')
      result += "&#39;";
    else if (c == '\n')
      result += "<br>";
    else
      result += c;
  }
  return result;
}
std::string Base64(const std::string &value, bool wrap = false) {
  std::string encoded(4 * ((value.size() + 2) / 3) + 1, '\0');
  const int count =
      EVP_EncodeBlock(reinterpret_cast<unsigned char *>(encoded.data()),
                      reinterpret_cast<const unsigned char *>(value.data()),
                      static_cast<int>(value.size()));
  if (count < 0)
    throw DeliveryError("email_encoding_failed", true);
  encoded.resize(static_cast<std::size_t>(count));
  if (!wrap)
    return encoded;
  std::string output;
  for (std::size_t i = 0; i < encoded.size(); i += 76)
    output += encoded.substr(i, 76) + "\r\n";
  return output;
}
std::string EncodedSubject(const std::string &value) {
  std::string result;
  for (std::size_t begin = 0; begin < value.size();) {
    std::size_t end = std::min(begin + 42, value.size());
    while (end < value.size() && end > begin &&
           (static_cast<unsigned char>(value[end]) & 0xc0) == 0x80)
      --end;
    if (!result.empty())
      result += "\r\n ";
    result += "=?UTF-8?B?" + Base64(value.substr(begin, end - begin)) + "?=";
    begin = end;
  }
  return result;
}
std::string Scalar(const nlohmann::json &value, const char *key) {
  auto it = value.find(key);
  if (it == value.end() || it->is_null() || it->is_structured())
    return {};
  return Clean(it->is_string() ? it->get<std::string>() : it->dump(), 256);
}
struct Upload {
  const std::string *data;
  std::size_t position{};
};
std::size_t Read(char *ptr, std::size_t size, std::size_t count,
                 void *context) {
  auto &upload = *static_cast<Upload *>(context);
  auto bytes = std::min(size * count, upload.data->size() - upload.position);
  std::copy_n(upload.data->data() + upload.position, bytes, ptr);
  upload.position += bytes;
  return bytes;
}
} // namespace

bool ValidAddress(const std::string &address) {
  const auto at = address.find('@');
  if (at == std::string::npos || at == 0 || at > 64 || address.front() == '.' ||
      address[at - 1] == '.' ||
      address.substr(0, at).find("..") != std::string::npos)
    return false;
  return address.size() <= 254 &&
         std::regex_match(
             address,
             std::regex(
                 R"([A-Za-z0-9.!#$%&'*+/=?^_`{|}~-]+@[A-Za-z0-9](?:[A-Za-z0-9-]*[A-Za-z0-9])?(?:\.[A-Za-z0-9](?:[A-Za-z0-9-]*[A-Za-z0-9])?)+)"));
}
Message Render(const std::string &product, const nlohmann::json &event) {
  const auto title = Clean(event.value("title", "Service notification"), 160);
  const auto summary =
      Clean(event.value("summary", event.value("message", "")));
  const auto severity = Clean(event.value("severity", "info"), 32);
  const auto colour =
      severity == "critical" || severity == "error" || severity == "high"
          ? "#ff8a96"
      : severity == "warning" || severity == "medium" ? "#ffd55e"
                                                      : "#78beff";
  Message result;
  result.subject = "[" + product + "][" + severity + "] " + title;
  result.text =
      product + "\n" + severity + " | " + title + "\n\n" + summary + "\n\n";
  std::string rows;
  for (const auto &[key, label] : {std::pair{"type", "Event"},
                                   {"time", "Time (UTC)"},
                                   {"plane", "Plane"},
                                   {"node", "Node"},
                                   {"worker", "Worker"},
                                   {"run", "Training run"},
                                   {"status", "Status"},
                                   {"code", "Error code"},
                                   {"duration", "Duration"},
                                   {"occurrence_count", "Occurrences"}}) {
    const auto value = Scalar(event, key);
    if (value.empty())
      continue;
    result.text += std::string(label) + ": " + value + "\n";
    rows += "<tr><td style=\"padding:10px 12px;border-bottom:1px solid "
            "#355578;color:#a7c4ea;width:35%;vertical-align:top\">" +
            std::string(label) +
            "</td><td style=\"padding:10px 12px;border-bottom:1px solid "
            "#355578;color:#eef6ff;overflow-wrap:anywhere\">" +
            Escape(value) + "</td></tr>";
  }
  const auto run_url = event.value("run_url", std::string{});
  if (std::regex_match(
          run_url,
          std::regex(
              R"(https://[A-Za-z0-9.-]+(:[0-9]+)?/[A-Za-z0-9_./?=&%-]*)"))) {
    result.text += "Open training run: " + run_url + "\n";
    rows += "<tr><td colspan=\"2\" style=\"padding:16px 12px\"><a "
            "style=\"color:#78beff\" href=\"" +
            Escape(run_url) + "\">Open training run</a></td></tr>";
  }
  result.text += "\nService Notifications\nManage email notifications in your "
                 "Settings.\n";
  result.html =
      "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta "
      "name=\"viewport\" content=\"width=device-width,initial-scale=1\"><meta "
      "name=\"color-scheme\" content=\"dark\"></head><body "
      "style=\"margin:0;padding:0;background:#020b17;color:#eef6ff;font-family:"
      "'Segoe UI',Arial,sans-serif\">"
      "<table role=\"presentation\" "
      "style=\"width:100%;border-collapse:collapse;background:#020b17\"><tr><"
      "td align=\"center\" style=\"padding:28px 12px\"><table "
      "role=\"presentation\" style=\"width:100%;max-width:640px;border:1px "
      "solid #355578;border-radius:18px;background:#07162c\">"
      "<tr><td style=\"padding:28px 28px 20px;border-bottom:1px solid "
      "#355578\"><div "
      "style=\"color:#78beff;font-size:23px;font-weight:700;letter-spacing:"
      "2px\">" +
      Escape(product) +
      "</div><div "
      "style=\"color:#a7c4ea;font-size:12px;margin-top:8px\">SERVICE "
      "NOTIFICATIONS</div></td></tr>"
      "<tr><td style=\"padding:28px\"><span "
      "style=\"display:inline-block;padding:5px "
      "10px;background:#0a2343;border-radius:6px;color:" +
      colour + ";font-size:12px;font-weight:700\">" + Escape(severity) +
      "</span><h1 style=\"font-size:24px;line-height:1.3;margin:18px "
      "0;color:#eef6ff\">" +
      Escape(title) +
      "</h1><p "
      "style=\"font-size:15px;line-height:1.6;margin:0;color:#eef6ff;overflow-"
      "wrap:anywhere\">" +
      Escape(summary) +
      "</p></td></tr>"
      "<tr><td style=\"padding:0 16px 28px\"><table "
      "style=\"width:100%;border-collapse:collapse;font-size:13px;line-height:"
      "1.5\">" +
      rows +
      "</table></td></tr>"
      "<tr><td style=\"padding:20px 28px;border-top:1px solid "
      "#355578;color:#a7c4ea;font-size:12px;line-height:1.6\">Service "
      "Notifications<br>Manage email notifications in your user "
      "profile.</td></tr></table></td></tr></table></body></html>";
  return result;
}
void Send(const std::filesystem::path &config_file,
          const std::string &recipient, const std::string &delivery_id,
          const Message &message) {
  if (!ValidAddress(recipient) ||
      !std::regex_match(delivery_id, std::regex("[A-Za-z0-9-]{1,120}")))
    throw DeliveryError("email_recipient_invalid", true);
  const auto mode = std::filesystem::status(config_file).permissions();
  if ((mode & (std::filesystem::perms::group_all |
               std::filesystem::perms::others_all)) !=
      std::filesystem::perms::none)
    throw DeliveryError("email_credentials_permissions", true);
  std::ifstream input(config_file);
  if (!input)
    throw DeliveryError("email_transport_not_configured", true);
  std::string host, username, password, ca;
  int port;
  try {
    const auto config = nlohmann::json::parse(input);
    host = config.at("host").get<std::string>();
    username = config.at("username").get<std::string>();
    password = config.at("password").get<std::string>();
    const auto configured_port = config.value("port", nlohmann::json(587));
    if (!configured_port.is_number_integer() || configured_port < 1 ||
        configured_port > 65535)
      throw DeliveryError("email_transport_invalid", true);
    port = configured_port.get<int>();
    ca = config.value("ca_file", "");
  } catch (const nlohmann::json::exception &) {
    throw DeliveryError("email_transport_invalid", true);
  }
  static const std::regex host_pattern(
      R"([A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?)"
      R"((?:\.[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?)*)");
  if (host.size() > 253 || !std::regex_match(host, host_pattern) ||
      !ValidAddress(username) || password.empty())
    throw DeliveryError("email_transport_invalid", true);
  const auto sender_domain = username.substr(username.find('@') + 1);
  static std::once_flag initialized;
  std::call_once(initialized, [] {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
      throw DeliveryError("email_transport_unavailable", false);
  });
  std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(),
                                                           curl_easy_cleanup);
  if (!curl)
    throw DeliveryError("email_transport_unavailable", false);
  const auto url = "smtp://" + host + ":" + std::to_string(port);
  const auto boundary = "naim-" + delivery_id;
  const std::time_t now = std::time(nullptr);
  std::tm utc{};
#ifdef _WIN32
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif
  std::ostringstream date;
  date << std::put_time(&utc, "%a, %d %b %Y %H:%M:%S +0000");
  const std::string data =
      "Date: " + date.str() +
      "\r\nFrom: Service Notifications <" + username + ">\r\nTo: " +
      recipient + "\r\nMessage-ID: <" + delivery_id +
      "@" + sender_domain + ">\r\nSubject: " + EncodedSubject(message.subject) +
      "\r\nMIME-Version: 1.0\r\nAuto-Submitted: "
      "auto-generated\r\nContent-Type: multipart/alternative; boundary=\"" +
      boundary + "\"\r\n\r\n--" + boundary +
      "\r\nContent-Type: text/plain; "
      "charset=UTF-8\r\nContent-Transfer-Encoding: base64\r\n\r\n" +
      Base64(message.text, true) + "--" + boundary +
      "\r\nContent-Type: text/html; "
      "charset=UTF-8\r\nContent-Transfer-Encoding: base64\r\n\r\n" +
      Base64(message.html, true) + "--" + boundary + "--\r\n";
  Upload upload{&data};
  std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> recipients(
      curl_slist_append(nullptr, recipient.c_str()), curl_slist_free_all);
  if (!recipients)
    throw DeliveryError("email_transport_unavailable", false);
#define MAIL_OPTION(option, value)                                             \
  if (curl_easy_setopt(curl.get(), option, value) != CURLE_OK)                 \
  throw DeliveryError("email_transport_configuration_failed", true)
  MAIL_OPTION(CURLOPT_URL, url.c_str());
  MAIL_OPTION(CURLOPT_USERNAME, username.c_str());
  MAIL_OPTION(CURLOPT_PASSWORD, password.c_str());
  MAIL_OPTION(CURLOPT_USE_SSL, static_cast<long>(CURLUSESSL_ALL));
  MAIL_OPTION(CURLOPT_SSL_VERIFYPEER, 1L);
  MAIL_OPTION(CURLOPT_SSL_VERIFYHOST, 2L);
  MAIL_OPTION(CURLOPT_CONNECTTIMEOUT, 10L);
  MAIL_OPTION(CURLOPT_TIMEOUT, 30L);
  MAIL_OPTION(CURLOPT_NOSIGNAL, 1L);
  MAIL_OPTION(CURLOPT_MAIL_FROM, username.c_str());
  MAIL_OPTION(CURLOPT_MAIL_RCPT, recipients.get());
  MAIL_OPTION(CURLOPT_READFUNCTION, Read);
  MAIL_OPTION(CURLOPT_READDATA, &upload);
  MAIL_OPTION(CURLOPT_UPLOAD, 1L);
  if (!ca.empty()) {
    MAIL_OPTION(CURLOPT_CAINFO, ca.c_str());
  }
#undef MAIL_OPTION
  const auto result = curl_easy_perform(curl.get());
  long response = 0;
  curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &response);
  if (result != CURLE_OK) {
    const bool permanent = response >= 500 || result == CURLE_LOGIN_DENIED ||
                           result == CURLE_PEER_FAILED_VERIFICATION;
    throw DeliveryError(permanent ? "email_delivery_rejected"
                                  : "email_delivery_unavailable",
                        permanent);
  }
}
} // namespace service_notifications
