#include "notifications/email_service.h"
#include "notifications/mail.hpp"
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sqlite3.h>
#include <stdexcept>
using nlohmann::json;
void Expect(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
int main(int argc, char **argv) {
  try {
    if (argc == 3 && std::string(argv[1]) == "--smtp") {
      service_notifications::Send(
          argv[2], "recipient@example.com", "tls-test",
          service_notifications::Render("NAIM", {{"title", "TLS test"}}));
      return 0;
    }
    auto path =
        std::filesystem::temp_directory_path() /
        ("naim-email-test-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".sqlite");
    struct Cleanup {
      std::filesystem::path p;
      ~Cleanup() { std::filesystem::remove(p); }
    } cleanup{path};
    sqlite3 *db{};
    sqlite3_open(path.c_str(), &db);
    const auto sql = [db](const char *text) {
      if (sqlite3_exec(db, text, nullptr, nullptr, nullptr) != SQLITE_OK)
        throw std::runtime_error(sqlite3_errmsg(db));
    };
    sql("CREATE TABLE users(id INTEGER PRIMARY KEY,role TEXT); INSERT INTO "
        "users VALUES(1,'admin'),(2,'user'); CREATE TABLE event_log(id INTEGER "
        "PRIMARY KEY,category TEXT,event_type TEXT,severity TEXT,message "
        "TEXT,created_at TEXT,plane_name TEXT,node_name TEXT,worker_name "
        "TEXT); INSERT INTO event_log "
        "VALUES(1,'plane','failed','error','Historical "
        "error','2026-10-15T12:00:00Z','test','','');");
    const auto event = [&](const char *type, const char *severity) {
      std::string query =
          "INSERT INTO "
          "event_log(category,event_type,severity,message,created_at,plane_"
          "name,node_name,worker_name) VALUES('plane','" +
          std::string(type) + "','" + severity +
          "','Synthetic event','2026-10-15T12:00:00Z','test','','')";
      sql(query.c_str());
    };
    int sent = 0;
    auto sender = [&](const auto &address, const auto &, const auto &) {
      Expect(address == "one@example.com", "wrong recipient");
      ++sent;
    };
    {
      naim::controller::EmailService service(path.string());
      Expect(!service.Settings(2)["enabled"].get<bool>(),
             "new users must be unconfigured");
      service.Configure(1, {{"email", "one@example.com"}});
      service.Pump(sender);
      Expect(sent == 0, "historical event replayed");
      event("failed", "error");
      service.Pump(sender);
      service.Pump(sender);
      Expect(sent == 1, "event dedupe failed");
      event("healthy", "info");
      service.Pump(sender);
      Expect(sent == 2, "reported problem recovery missing");
      event("healthy", "info");
      service.Pump(sender);
      Expect(sent == 2, "unreported recovery sent");
      Expect(service.Deliveries(2)["items"].empty(),
             "other user sees private history");
      service.Test(1);
      service.Configure(1, {{"enabled", false}});
      service.Pump(sender);
      Expect(sent == 2, "disabled queue was delivered");
      auto off = service.Configure(1, {{"recoveries", false}});
      Expect(!off["enabled"].get<bool>(), "editing re-enabled an explicit off");
      service.Configure(
          1, {{"enabled", true}, {"severities", json::array({"critical"})}});
      event("failed", "error");
      service.Pump(sender);
      Expect(sent == 2, "severity filter ignored");
      event("failed", "critical");
      service.Pump([](const auto &, const auto &, const auto &) {
        throw service_notifications::DeliveryError("email_delivery_unavailable",
                                                   false);
      });
      bool pending = false;
      const auto deliveries = service.Deliveries(1);
      for (const auto &delivery : deliveries.at("items"))
        pending |= delivery.value("status", "") == "pending";
      Expect(pending, "transient failure did not queue retry");
      sql("UPDATE notification_email_delivery SET next_attempt=0 WHERE "
          "status='pending'");
    }
    {
      naim::controller::EmailService restarted(path.string());
      restarted.Pump(sender);
      Expect(sent == 3, "durable retry lost after restart");
      sql("UPDATE notification_email_delivery SET created_at=0 WHERE id LIKE "
          "'naim-test-%'");
      restarted.Test(1);
      sql("DELETE FROM users WHERE id=1");
      restarted.Pump(sender);
      Expect(sent == 3, "deleted user received pending test");
    }
    {
      naim::controller::EmailService service(path.string());
      service.Configure(2, {{"email", "two@example.com"}});
      event("failed", "critical");
      service.Pump([](const auto &, const auto &, const auto &) {
        throw service_notifications::DeliveryError("email_delivery_rejected",
                                                   true);
      });
      event("healthy", "info");
      int recoveries = 0;
      service.Pump(
          [&](const auto &, const auto &, const auto &) { ++recoveries; });
      Expect(recoveries == 0,
             "recovery sent for a problem email that was rejected");
    }
    {
      sql("CREATE TABLE model_training_runs(id TEXT PRIMARY KEY,payload_json "
          "TEXT NOT NULL)");
      sql("UPDATE users SET role='training_operator' WHERE id=2");
      sql(R"(INSERT INTO model_training_runs VALUES('workflow-mail','{"notifications":{"enabled":true,"user_id":2,"events":["completed","failed"]}}'))");
      naim::controller::EmailService service(path.string());
      service.Configure(2, {{"enabled", true},
                            {"severities", json::array({"error", "critical"})},
                            {"recoveries", false}});
      sql("INSERT INTO "
          "event_log(category,event_type,severity,message,plane_name) "
          "VALUES('training','completed','info','Training "
          "finished','workflow-mail')");
      int run_messages = 0;
      auto deliver = [&](const auto &address, const auto &,
                         const auto &payload) {
        Expect(address == "two@example.com",
               "training used a different recipient");
        Expect(payload.at("type") == "training.completed",
               "wrong training notification");
        ++run_messages;
      };
      service.Pump(deliver);
      service.Pump(deliver);
      Expect(run_messages == 1,
             "run completion was filtered or delivered twice");
      sql(R"(UPDATE model_training_runs SET payload_json='{"notifications":{"enabled":false,"user_id":2,"events":["completed","failed"]}}')");
      sql("INSERT INTO "
          "event_log(category,event_type,severity,message,plane_name) "
          "VALUES('training','failed','error','Training "
          "failed','workflow-mail')");
      service.Pump(deliver);
      Expect(run_messages == 1, "disabled run subscription sent an error");
    }
    sqlite3_close(db);
    {
      const auto invalid_config = path.string() + ".json";
      {
        std::ofstream out(invalid_config);
        out << R"({"password":"private-unfinished)";
      }
      std::filesystem::permissions(invalid_config,
                                   std::filesystem::perms::owner_read |
                                       std::filesystem::perms::owner_write);
      bool safe_error = false;
      try {
        service_notifications::Send(
            invalid_config, "recipient@example.com", "invalid-config",
            service_notifications::Render("NAIM", {{"title", "Test"}}));
      } catch (const service_notifications::DeliveryError &error) {
        safe_error = std::string(error.what()) == "email_transport_invalid";
      }
      std::filesystem::remove(invalid_config);
      Expect(safe_error,
             "malformed credentials must return a safe transport error");
    }
    auto message = service_notifications::Render(
        "NAIM", {{"title", "<script>alert(1)</script>"},
                 {"summary", "https://example.com password=private"},
                 {"severity", "critical"},
                 {"payload", {{"secret", "private"}}}});
    Expect(message.html.find("<script>") == std::string::npos &&
               message.html.find("href=") == std::string::npos,
           "unsafe email markup");
    Expect(message.text.find("https://") == std::string::npos &&
               message.text.find("private") == std::string::npos,
           "link or secret leaked");
    Expect(service_notifications::ValidAddress("valid+mail@example.com") &&
               !service_notifications::ValidAddress(".bad@example.com") &&
               !service_notifications::ValidAddress("a..b@example.com") &&
               !service_notifications::ValidAddress("evil\r\n@example.com"),
           "address validation failed");
    if (argc == 3 && std::string(argv[1]) == "--preview") {
      std::ofstream out(argv[2]);
      out << service_notifications::Render(
                 "NAIM Sentinel",
                 {{"title", "Service status changed"},
                  {"summary", "A synthetic service check detected a change. "
                              "This preview contains no production data."},
                  {"severity", "warning"},
                  {"status", "degraded"},
                  {"time", "2026-10-15T12:00:00Z"},
                  {"node", "Preview node"}})
                 .html;
    }
    std::cout << "Email notification tests passed\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
