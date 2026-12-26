#include <httplib.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "client_test_tls_server.h"
#include "naim/client/client.h"
#include "naim/client/client_request_error.h"
#include "naim/client/client_transport_error.h"
#include "naim/client/model_cache.h"
#include "naim/client/sha256.h"
#include "naim/operations/operation_input_schema.h"
#include "naim/operations/operation_registry.h"

namespace {

using naim::client::Client;
using naim::client::ClientCredentials;
using naim::client::ClientOptions;
using naim::client::ClientRequest;
using naim::client::ClientRequestError;
using naim::client::ClientTransportError;
using naim::operations::Operation;
using naim::operations::OperationRegistry;
using nlohmann::json;

const std::string kSecret = "secret-credential-of-the-test";

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

// An HTTP server on 127.0.0.1 that keeps the requests.
class Server final {
 public:
  explicit Server(const httplib::Server::Handler& answer) {
    const auto handler = [this, answer](const httplib::Request& request,
                                        httplib::Response& response) {
      {
        const std::lock_guard lock(mutex_);
        requests_.push_back(request);
      }
      answer(request, response);
    };
    server_.Get(".*", handler);
    server_.Post(".*", handler);
    server_.Put(".*", handler);
    server_.Patch(".*", handler);
    server_.Delete(".*", handler);
    port_ = server_.bind_to_any_port("127.0.0.1");
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }
  ~Server() {
    server_.stop();
    thread_.join();
  }

  std::string Address() const { return "http://127.0.0.1:" + std::to_string(port_); }
  std::vector<httplib::Request> Requests() {
    const std::lock_guard lock(mutex_);
    return requests_;
  }

 private:
  httplib::Server server_;
  std::mutex mutex_;
  std::vector<httplib::Request> requests_;
  int port_ = 0;
  std::thread thread_;
};

void AnswerOk(const httplib::Request&, httplib::Response& response) {
  response.set_content(R"({"ok":true})", "application/json");
}

// Sets or removes a variable of the environment and restores it.
class Variable final {
 public:
  Variable(std::string name, const std::optional<std::string>& value) : name_(std::move(name)) {
    if (const char* before = std::getenv(name_.c_str()); before != nullptr) {
      before_ = before;
    }
    Set(value);
  }
  ~Variable() { Set(before_); }
  Variable(const Variable&) = delete;
  Variable& operator=(const Variable&) = delete;

 private:
  void Set(const std::optional<std::string>& value) const {
    if (value) {
      setenv(name_.c_str(), value->c_str(), 1);
    } else {
      unsetenv(name_.c_str());
    }
  }

  std::string name_;
  std::optional<std::string> before_;
};

// A new folder. It is deleted also after a failure.
class Folder final {
 public:
  Folder()
      : path(std::filesystem::temp_directory_path() /
             ("naim-client-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
    std::filesystem::create_directory(path);
  }
  ~Folder() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }

  const std::filesystem::path path;
};

// The request must fail for this reason. The text of the error must not have
// the credential.
void ExpectError(const Client& client, const ClientRequest& request, const std::string& reason) {
  std::string text;
  try {
    client.Call(request).Json();
  } catch (const ClientTransportError& error) {
    text = error.what();
  }
  Expect(text.contains(reason), "expected the error: " + reason + ", but: " + text);
  Expect(!text.contains(kSecret), "the error text has the credential: " + text);
}

json Body(const Operation& operation) {
  json body = json::object();
  if (operation.revision) {
    body["revision"] = *operation.revision;
  }
  for (const auto& field : operation.fields) {
    body[field.name] = "x";
  }
  return body;
}

// The expected requests come from routes.json, not from the registry.
void TestEachOperation() {
  std::ifstream file(NAIM_API_ROUTES_FILE);
  std::map<std::string, json> routes;
  const auto table = json::parse(file);
  for (const auto& route : table) {
    for (const auto& operation : route.value("operations", json::array())) {
      routes[operation] = route;
    }
  }
  Server server(AnswerOk);
  const Client client(server.Address(), ClientCredentials::AccessKey(kSecret));
  std::size_t sent = 0;
  for (const auto& operation : OperationRegistry::All()) {
    const auto& route = routes.at(operation.name);
    const bool forwarded = route.at("method") == "*";
    const auto method = forwarded ? "PUT" : route.at("method").get<std::string>();
    ClientRequest request{.operation = operation.name, .method = forwarded ? method : ""};
    auto path = route.at("path").get<std::string>();
    for (const auto& pattern :
         naim::operations::OperationInputSchema::PathArguments(operation.path)) {
      const auto name = pattern.substr(0, pattern.find('*'));
      request.arguments[name] = "value-" + name;
      path.replace(path.find("{" + pattern + "}"), pattern.size() + 2, "value-" + name);
    }
    if (operation.body) {
      request.body = Body(operation);
    }
    for (const auto& field : route.value("query", json::array())) {
      path += (request.query.empty() ? "?" : "&") + field.get<std::string>() + "=x";
      request.query.emplace_back(field, "x");
    }
    if (operation.stream) {
      std::string text;
      try {
        client.Call(request);
      } catch (const ClientRequestError& error) {
        text = error.what();
      }
      Expect(text.contains("is a stream"),
             operation.name + " is a stream, but the client waits for its end");
      continue;
    }
    const auto response = client.Call(request);
    Expect(response.Succeeded() && response.Json() == json{{"ok", true}} &&
               response.headers.at("content-type") == "application/json",
           operation.name + " has a wrong answer");
    const auto requests = server.Requests();
    Expect(requests.size() == ++sent, operation.name + " did not send one request");
    const auto& received = requests.back();
    Expect(received.method == method && received.target == path,
           operation.name + " sends " + received.method + " " + received.target);
    Expect(received.get_header_value("Authorization") == "Bearer " + kSecret,
           operation.name + " has no credential");
    Expect(received.body == (request.body ? request.body->dump() : ""),
           operation.name + " sends a wrong body");
    const std::string type = method == "GET" ? "" : "application/json";
    Expect(received.get_header_value("Content-Type") == type,
           operation.name + " sends a wrong content type");
  }
  Expect(sent > 250, "the test does not send the operations");
}

void TestRefusalIsAnAnswer() {
  Server server([](const httplib::Request&, httplib::Response& response) {
    response.status = 403;
    response.set_content(R"({"error":"forbidden"})", "application/json");
  });
  const auto response = Client(server.Address(), {}).Call({.operation = "planes.list"});
  Expect(!response.Succeeded() && response.status == 403 &&
             response.Json().at("error") == "forbidden",
         "a refusal is not the answer");
  Expect(!server.Requests().front().has_header("Authorization"), "there is an unknown credential");
}

void TestRedirectIsRefused() {
  Server other(AnswerOk);
  for (const int status : {301, 302, 303, 307, 308}) {
    Server server([&](const httplib::Request& request, httplib::Response& response) {
      response.status = status;
      response.set_header("Location", other.Address() + request.target + "?key=" + kSecret);
    });
    for (const auto& credentials :
         {ClientCredentials::AccessKey(kSecret), ClientCredentials::SessionToken(kSecret),
          ClientCredentials::Cookie(kSecret)}) {
      const Client client(server.Address(), credentials);
      for (const auto* operation : {"planes.get", "planes.start"}) {
        ExpectError(client, {.operation = operation, .arguments = {{"id", "a"}}},
                    "a redirect (HTTP status " + std::to_string(status));
      }
    }
    Expect(server.Requests().size() == 6, "the client sends a request again");
  }
  Expect(other.Requests().empty(), "a redirect gives the request to another host");
}

void TestProxyOfTheEnvironmentIsNotUsed() {
  Server proxy(AnswerOk);
  Server server(AnswerOk);
  const Variable http("http_proxy", proxy.Address());
  const Variable all("all_proxy", proxy.Address());
  const Variable none("no_proxy", std::nullopt);
  const Variable upper_none("NO_PROXY", std::nullopt);
  Client(server.Address(), ClientCredentials::AccessKey(kSecret))
      .Call({.operation = "planes.list"});
  Expect(proxy.Requests().empty() && server.Requests().size() == 1,
         "a proxy gets the credential");
}

void TestErrorsHaveNoCredential() {
  const auto key = ClientCredentials::AccessKey(kSecret);
  const ClientRequest list{.operation = "events.list", .query = {{"plane", kSecret}}};
  // No program listens on port 1.
  ExpectError(Client("http://127.0.0.1:1", key), list, "connect");

  // This controller gives the credential back.
  Server echo([](const httplib::Request& request, httplib::Response& response) {
    response.set_content("{" + request.get_header_value("Authorization"), "application/json");
  });
  ExpectError(Client(echo.Address(), key), list, "not JSON");
  ExpectError(Client(echo.Address(), key, {.max_response_bytes = 10}), list,
              "larger than the limit");
  const ClientOptions exact{.max_response_bytes = kSecret.size() + 8};
  Expect(Client(echo.Address(), key, exact).Call(list).body.size() == exact.max_response_bytes,
         "an answer with the size of the limit is refused");

  Server slow([](const httplib::Request&, httplib::Response&) {
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
  });
  ExpectError(Client(slow.Address(), key, {.timeout = std::chrono::milliseconds(100)}), list,
              "Timeout");
  // The shorter limit applies.
  auto limited = list;
  limited.timeout = std::chrono::milliseconds(100);
  ExpectError(Client(slow.Address(), key), limited, "Timeout");
  ExpectError(Client(slow.Address(), key, {.timeout = std::chrono::seconds(60)}), limited,
              "Timeout");
  limited.timeout = std::chrono::seconds(60);
  ExpectError(Client(slow.Address(), key, {.timeout = std::chrono::milliseconds(100)}), limited,
              "Timeout");
}

void TestWrongCredentials() {
  for (const auto& value :
       {kSecret + "\r\nX-Other: 1", kSecret + "\n", kSecret + '\0' + "a", kSecret + "\xC3\xBC",
        std::string(), std::string(" ")}) {
    for (const auto make : {&ClientCredentials::AccessKey, &ClientCredentials::SessionToken,
                            &ClientCredentials::Cookie}) {
      std::string text;
      try {
        make(value);
      } catch (const ClientRequestError& error) {
        text = error.what();
      }
      Expect(!text.empty(), "a wrong credential is accepted");
      Expect(!text.contains(kSecret), "the error text has the credential");
    }
  }
}

void TestCredentialsOfTheEnvironment() {
  const std::vector<std::pair<std::string, std::string>> variables{
      {"NAIM_CONTROLLER_COOKIE", "Cookie"},
      {"NAIM_CONTROLLER_BEARER_TOKEN", "Authorization"},
      {"NAIM_CONTROLLER_TOKEN", "X-NAIM-Session-Token"},
      {"NAIM_CONTROLLER_SESSION_TOKEN", "X-NAIM-Session-Token"}};
  std::vector<std::unique_ptr<Variable>> removed;
  for (const auto& [variable, header] : variables) {
    removed.push_back(std::make_unique<Variable>(variable, std::nullopt));
  }
  Expect(!ClientCredentials::FromEnvironment().Header(), "there is a credential without a value");
  // The client takes each next variable before the others. This list is
  // deleted before the other list, which restores the first values.
  std::vector<std::unique_ptr<Variable>> added;
  for (const auto& [variable, header] : variables) {
    added.push_back(std::make_unique<Variable>(variable, variable));
    const auto found = ClientCredentials::FromEnvironment().Header();
    const auto value = header == "Authorization" ? "Bearer " + variable : variable;
    Expect(found && found->first == header && found->second == value,
           variable + " gives a wrong header");
  }
  added.push_back(
      std::make_unique<Variable>("NAIM_CONTROLLER_SESSION_TOKEN", "with a line end\r\n"));
  Expect(ClientCredentials::FromEnvironment().Header()->second == "with a line end",
         "the credential has a line end");
}

void TestCertificateIsChecked() {
  const Folder folder;
  const naim::client::ClientTestTlsServer server(folder.path);
  const auto key = ClientCredentials::AccessKey(kSecret);
  const ClientRequest list{.operation = "planes.list"};
  const ClientOptions trusted{.ca_file = server.Certificate().string()};
  const auto address = "https://127.0.0.1:" + server.Port();
  Expect(Client(address, key, trusted).Call(list).Succeeded() && server.Requests() == 1,
         "HTTPS does not work");
  ExpectError(Client(address, key), list, "certificate");
  // The certificate is for 127.0.0.1, not for this name.
  ExpectError(Client("https://localhost:" + server.Port(), key, trusted), list, "certificate");
  Expect(server.Requests() == 1, "a server that is not trusted gets the credential");
}

#ifdef __linux__
void TestModelCacheEviction() {
  namespace fs = std::filesystem;
  using naim::client::AcquireCachedModel;
  using naim::client::HasCachedModel;
  using naim::client::Sha256;

  const Folder folder;
  fs::permissions(folder.path, fs::perms::owner_all);
  const auto populate = [&](std::string_view contents, std::chrono::hours age) {
    const auto digest = Sha256::Of(contents);
    const auto path = folder.path / (digest + ".gguf");
    std::ofstream(path, std::ios::binary) << contents;
    fs::last_write_time(path, fs::file_time_type::clock::now() - age);
    return digest;
  };
  using namespace std::chrono_literals;
  const auto locked = populate("GGUA", 3h);
  const auto resident = populate("GGUB", 2h);
  const auto unused = populate("GGUC", 1h);
  const auto extra = folder.path / "manual.gguf";
  std::ofstream(extra) << "Leave this file in place.";

  const auto active = AcquireCachedModel(nullptr, "", locked, 4, folder.path, 12);
  Expect(static_cast<bool>(active), "offline cache verification failed");
  const auto download = Sha256::Of("GGUF");
  Expect(!AcquireCachedModel(nullptr, "", download, 4, folder.path, 12),
         "offline cache miss accepted");

  Server server([](const httplib::Request& request, httplib::Response& response) {
    response.set_content(
        json{{"model_id", request.get_param_value("model_id")}, {"offset", 0}, {"size_bytes", 4},
             {"data_base64", request.get_param_value("model_id") == "other" ? "R0dVQw==" : "R0dVRg=="}}.dump(),
        "application/json");
  });
  const Client client(server.Address(), ClientCredentials::AccessKey(kSecret));
  const auto protected_digests = [&] { return std::vector<std::string>{resident}; };
  bool insufficient = false;
  try {
    AcquireCachedModel(&client, "export", download, 4, folder.path, 8, protected_digests);
  } catch (const ClientRequestError& error) {
    insufficient = std::string_view(error.what()).contains("quota");
  }
  Expect(insufficient && server.Requests().empty(), "download started with insufficient space");
  Expect(HasCachedModel(unused, 4, folder.path), "failed preflight evicted a valid file");

  // Give the active and resident files the oldest timestamps to exercise both guards.
  fs::last_write_time(folder.path / (locked + ".gguf"), fs::file_time_type::clock::now() - 3h);
  const auto fetched = AcquireCachedModel(&client, "export", download, 4, folder.path, 12,
                                          protected_digests);
  Expect(fetched.downloaded && fetched.evicted == 1, "quota cleanup did not evict one file");
  Expect(!HasCachedModel(unused, 4, folder.path), "unused file was not evicted");
  Expect(HasCachedModel(locked, 4, folder.path) && HasCachedModel(resident, 4, folder.path),
         "cleanup removed an active file");
  Expect(fs::exists(extra), "cleanup touched an unrelated file");

  // Make both disposable files eligible and verify that the oldest is selected.
  const auto oldest = populate("GGUD", 5h);
  const auto newer = populate("GGUE", 4h);
  const auto second = AcquireCachedModel(&client, "other", unused, 4, folder.path, 20,
                                         protected_digests);
  Expect(second.downloaded && second.evicted == 1, "quota cleanup removed the wrong count");
  Expect(!HasCachedModel(oldest, 4, folder.path) && HasCachedModel(newer, 4, folder.path),
         "quota cleanup did not evict the least recently used model");
}

void TestModelBundleCache() {
  namespace fs = std::filesystem;
  using naim::client::AcquireCachedModel;
  using naim::client::AcquireCachedModelBundle;
  using naim::client::HasCachedModelBundle;
  using naim::client::Sha256;

  const Folder folder;
  fs::permissions(folder.path, fs::perms::owner_all);
  const std::map<std::string, std::string> files{
      {"config.json", "{}"},
      {"model-00001.safetensors", "file one"},
      {"model-00002.safetensors", "file two"},
      {"model.safetensors.index.json",
       R"({"weight_map":{"a":"model-00001.safetensors","b":"model-00002.safetensors"}})"}};
  auto records = json::array();
  std::uint64_t size = 0;
  std::vector<std::string> content;
  for (const auto& [name, bytes] : files) {
    records.push_back(
        {{"name", name}, {"sha256", Sha256::Of(bytes)}, {"size_bytes", bytes.size()}});
    content.push_back(bytes);
    size += bytes.size();
  }
  const auto manifest = json{{"files", records}, {"version", 1}}.dump();
  const auto pin = Sha256::Of(manifest);
  const auto gguf = Sha256::Of("GGUF");
  std::ofstream(folder.path / (gguf + ".gguf")) << "GGUF";
  Server server([&](const httplib::Request& request, httplib::Response& response) {
    if (request.path.ends_with("/bundle-manifest")) {
      response.set_content(manifest, "application/json");
    } else if (request.path.ends_with("/bundle-chunk")) {
      const auto i = std::stoul(request.get_param_value("file"));
      response.set_content(content.at(i), "application/octet-stream");
    } else {
      response.set_content(
          json{{"model_id", "gguf"}, {"offset", 0}, {"size_bytes", 4}, {"data_base64", "R0dVRg=="}}
              .dump(),
          "application/json");
    }
  });
  const Client client(server.Address(), ClientCredentials::AccessKey(kSecret));
  Expect(!HasCachedModelBundle(pin, size, folder.path), "bundle cache should start empty");
  auto lease = AcquireCachedModelBundle(&client, "bundle", pin, size, folder.path, size);
  Expect(lease.downloaded && lease.evicted == 1, "bundle did not share quota with GGUF");
  Expect(HasCachedModelBundle(pin, size, folder.path), "complete bundle not published");
  const auto directory = folder.path / ("bundle-" + pin);
  Expect(fs::exists(directory / "model-00001.safetensors"), "bundle file name not preserved");
  Expect(static_cast<bool>(AcquireCachedModelBundle(nullptr, "", pin, size, folder.path, size)),
         "offline bundle is unavailable");
  const auto refused = [&](const std::function<std::vector<std::string>()>& protected_digests) {
    try {
      AcquireCachedModel(&client, "gguf", gguf, 4, folder.path, size, protected_digests);
      return false;
    } catch (const ClientRequestError&) {
      return true;
    }
  };
  Expect(refused({}), "active bundle was evicted");
  lease.pin.reset();
  Expect(refused([&] { return std::vector<std::string>{"bundle-" + pin}; }),
         "mounted bundle was evicted");
  fs::permissions(directory / "config.json", fs::perms::owner_all, fs::perm_options::add);
  std::ofstream(directory / "config.json") << "[]";
  Expect(!AcquireCachedModelBundle(nullptr, "", pin, size, folder.path, size),
         "offline bundle allowed damaged configuration");
  auto repaired = AcquireCachedModelBundle(&client, "bundle", pin, size, folder.path, size);
  Expect(repaired.downloaded, "online bundle did not repair damaged configuration");
  repaired.pin.reset();
  const auto single = AcquireCachedModel(&client, "gguf", gguf, 4, folder.path, size);
  Expect(single.downloaded && single.evicted == 1 && !fs::exists(directory),
         "GGUF admission did not evict an unused bundle");
}

void TestOfflineCacheRejectsCorruptData() {
  namespace fs = std::filesystem;
  using naim::client::AcquireCachedModel;
  const Folder folder;
  fs::permissions(folder.path, fs::perms::owner_all);
  const auto digest = naim::client::Sha256::Of("GGUF");
  const auto path = folder.path / (digest + ".gguf");
  std::ofstream(path) << "GGUX";
  Expect(!AcquireCachedModel(nullptr, "", digest, 4, folder.path, 4),
         "offline cache accepted a file with the wrong digest");
  Expect(fs::exists(path), "offline cache changed the model file");
}
#endif

}  // namespace

int client_tests() {
  TestEachOperation();
  TestRefusalIsAnAnswer();
  TestRedirectIsRefused();
  TestProxyOfTheEnvironmentIsNotUsed();
  TestErrorsHaveNoCredential();
  TestWrongCredentials();
  TestCredentialsOfTheEnvironment();
  TestCertificateIsChecked();
#ifdef __linux__
  TestModelCacheEviction();
  TestModelBundleCache();
  TestOfflineCacheRejectsCorruptData();
#endif
  return 0;
}
