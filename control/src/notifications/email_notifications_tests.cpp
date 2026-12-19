#include "naim/control/notifications/email_service.h"
#include "default_settings.h"
#include "naim/control/notifications/mail.hpp"
#include "naim/state/sqlite_statement.h"
#include <chrono>
#include <cstdlib>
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
int email_notifications_tests() {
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
    const naim::controller::PublicLinks links{.url = "https://example.com/naim/",
                                              .training_run_path = "/training?run={}"};
    int sent = 0;
    auto sender = [&](const auto &address, const auto &, const auto &) {
      Expect(address == "one@example.com", "wrong recipient");
      ++sent;
    };
    {
      naim::controller::EmailService service(path.string(),
                                             naim::test::kDefaultSettings.control.mail, links);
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
      sql("UPDATE notification_email_transport SET retry_at=0");
    }
    {
      naim::controller::EmailService restarted(path.string(),
                                               naim::test::kDefaultSettings.control.mail, links);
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
      naim::controller::EmailService service(path.string(),
                                             naim::test::kDefaultSettings.control.mail, links);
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
      naim::controller::EmailService service(path.string(),
                                             naim::test::kDefaultSettings.control.mail, links);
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
        Expect(payload.at("run_url") ==
                   "https://example.com/naim/training?run=workflow-mail",
               "wrong link to the training run");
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
    {
      sql("INSERT INTO users VALUES(3,'admin')");
      naim::controller::EmailService service(path.string(),
                                             naim::test::kDefaultSettings.control.mail, links);
      service.Configure(2, {{"enabled", false}});
      service.Configure(3, {{"email", "three@example.com"}});
      sql("INSERT INTO "
          "notification_email_delivery(id,user_id,revision,recipient,"
          "payload,status,attempts,next_attempt,created_at,last_error) VALUES"
          "('deleted-owner-backoff',1,1,'one@example.com','{}','pending',1,"
          "strftime('%s','now')+3600,strftime('%s','now'),'email_delivery_"
          "unavailable')");
      const auto runtime_error = [&](int request, const char *summary,
                                     const char *service_name = "vault") {
        const std::string query =
            "INSERT INTO event_log(category,event_type,severity,message,"
            "created_at,plane_name,node_name,worker_name) VALUES"
            "('runtime-request','failed','error','" +
            std::string(summary) +
            "','now','runtime-http-proxy:knowledge-vault:" + service_name +
            ":" + std::to_string(request) + "','compute','')";
        sql(query.c_str());
      };
      // Reconcile a queue created before grouping, rather than only new events.
      for (int index = 1; index <= 3; ++index) {
        const auto payload =
            json{{"type", "runtime-request.failed"},
                 {"severity", "error"},
                 {"summary", "Backend is unavailable"},
                 {"plane", "runtime-http-proxy:knowledge-vault:vault:" +
                               std::to_string(index)},
                 {"node", "compute"},
                 {"worker", ""}};
        const std::string insert =
            "INSERT INTO notification_email_delivery(id,user_id,revision,"
            "recipient,payload,status,attempts,next_attempt,created_at) VALUES"
            "('old-failure-" +
            std::to_string(index) +
            "',3,1,"
            "'three@example.com','" +
            payload.dump() + "','pending',0,0,strftime('%s','now')-7200)";
        sql(insert.c_str());
      }
      sql("INSERT INTO notification_email_problem VALUES(3,"
          "'runtime-request|runtime-http-proxy:knowledge-vault:vault:2|compute|"
          "',"
          "'old-failure-2')");
      sql(R"(INSERT INTO notification_email_delivery(id,user_id,revision,recipient,payload,status,attempts,next_attempt,created_at) VALUES('old-recovery',3,1,'three@example.com','{"type":"runtime-request.healthy","severity":"info","recovery_of":"old-failure-3"}','pending',0,0,strftime('%s','now')))");
      runtime_error(4, "Backend is unavailable");
      runtime_error(5, "Backend is unavailable");
      int delivered = 0;
      json last;
      auto deliver = [&](const auto &recipient, const auto &,
                         const auto &payload) {
        Expect(recipient == "three@example.com",
               "problem digest crossed users");
        last = payload;
        ++delivered;
      };
      service.Pump(deliver);
      Expect(delivered == 1 && last.value("occurrence_count", 0) == 5,
             "pending request failures were not merged with new occurrences");
      service.Pump(deliver);
      Expect(delivered == 2 && last.at("recovery_of") == "old-failure-1",
             "a queued recovery kept a cancelled duplicate reference");
      sql("INSERT INTO "
          "event_log(category,event_type,severity,message,plane_name,node_name)"
          " "
          "VALUES('runtime-request','healthy','info','Recovered',"
          "'runtime-http-proxy:knowledge-vault:vault:2','compute')");
      service.Pump(deliver);
      Expect(delivered == 3 && last.at("recovery_of") == "old-failure-1",
             "the unresolved problem kept a cancelled duplicate reference");
      runtime_error(6, "Backend is unavailable");
      service.Pump(deliver);
      Expect(delivered == 3, "a new request ID bypassed problem grouping");
      runtime_error(7, "A different backend error");
      service.Pump(deliver);
      runtime_error(8, "Backend is unavailable", "other-vault");
      service.Pump(deliver);
      Expect(delivered == 5, "different errors or services were grouped");
      sql("UPDATE notification_email_delivery SET created_at=0,"
          "payload=json_set(payload,'$.delivered_at',0) "
          "WHERE id='old-failure-1'");
      runtime_error(9, "Backend is unavailable");
      service.Pump(deliver);
      Expect(delivered == 6,
             "an old delivered problem suppressed a later reminder");

      runtime_error(10, "Transport retry check");
      int failures = 0;
      service.Pump([&](const auto &, const auto &, const auto &) {
        ++failures;
        throw service_notifications::DeliveryError("email_delivery_unavailable",
                                                   false);
      });
      Expect(failures == 1, "transport retry fixture did not run");
      sql("UPDATE notification_email_transport SET "
          "retry_at=strftime('%s','now')+3600");
      sql("UPDATE notification_email_delivery SET "
          "next_attempt=strftime('%s','now')+3600 "
          "WHERE status='pending' AND last_error='email_delivery_unavailable'");
      sql(R"(INSERT INTO model_training_runs VALUES('digest-run','{"notifications":{"enabled":true,"user_id":3,"events":["completed"]}}'))");
      sql(R"(INSERT INTO notification_email_delivery(id,user_id,revision,recipient,payload,status,attempts,next_attempt,created_at) VALUES('older-progress',3,1,'three@example.com','{"type":"training.progress","severity":"info","run":"digest-run"}','pending',0,0,strftime('%s','now')-7200),('recent-progress',3,1,'three@example.com','{"type":"training.progress","severity":"info","run":"digest-run"}','pending',0,0,strftime('%s','now')-3600))");
      sql("UPDATE notification_email_delivery SET attempts=1,"
          "last_error='email_delivery_unavailable',next_attempt=strftime('%s','"
          "now')+3600 "
          "WHERE id='older-progress'");
      sql("UPDATE notification_email_delivery SET next_attempt=0 WHERE "
          "user_id=3 "
          "AND status='pending' AND "
          "json_extract(payload,'$.type')!='training.progress'");

      sql("INSERT INTO "
          "event_log(category,event_type,severity,message,plane_name) "
          "VALUES('training','completed','info','Finished','digest-run')");
      naim::controller::EmailService restarted(path.string(),
                                               naim::test::kDefaultSettings.control.mail, links);
      restarted.Pump(deliver);
      Expect(delivered == 6,
             "a new message or restart bypassed transport backoff");
      int old_progress = 0;
      const auto queued = restarted.Deliveries(3);
      for (const auto &item : queued.at("items"))
        if (item.at("id") == "older-progress" ||
            item.at("id") == "recent-progress")
          old_progress += item.at("status") == "cancelled" ? 1 : 0;
      Expect(old_progress == 2,
             "completion did not supersede stale run progress");
      sql("DROP TABLE notification_email_transport");
      naim::controller::EmailService migrated(path.string(),
                                              naim::test::kDefaultSettings.control.mail, links);
      migrated.Pump(deliver);
      Expect(delivered == 6,
             "migration discarded the existing sender retry deadline");
      sql("DELETE FROM notification_email_delivery WHERE id='older-progress'");
      migrated.Pump(deliver);
      Expect(delivered == 6,
             "message retention discarded the sender retry deadline");
      sql("UPDATE notification_email_transport SET retry_at=0,retry_step=5");
      migrated.Pump([](const auto &, const auto &, const auto &payload) {
        Expect(payload.at("type") == "training.completed",
               "wrong retry fixture");
        throw service_notifications::DeliveryError("email_delivery_unavailable",
                                                   false);
      });
      {
        naim::SqliteStatement state(
            db,
            "SELECT retry_step FROM notification_email_transport WHERE id=1");
        Expect(state.StepRow() && sqlite3_column_int(state.raw(), 0) == 6,
               "a new message reset the shared sender retry step");
      }

      sql("UPDATE notification_email_delivery SET next_attempt=0 WHERE "
          "user_id=3");
      sql("UPDATE notification_email_transport SET retry_at=0");
      restarted.Pump(deliver);
      Expect(delivered == 7 && last.at("type") == "training.completed",
             "an owned run notification waited behind the error queue");
      restarted.Pump(deliver);
      Expect(delivered == 8 && last.at("summary") == "Transport retry check",
             "transport backoff lost the original queued notification");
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
    std::cout << "Email notification tests passed\n";
    return 0;
}
