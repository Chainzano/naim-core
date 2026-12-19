#pragma once

#include <openssl/types.h>

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>

namespace naim::client {

// An HTTPS server on 127.0.0.1 for the tests of the client. It makes its own
// certificate and answers each request with the status 200 and "{}".
class ClientTestTlsServer final {
 public:
  // The folder gets the certificate as a PEM file.
  explicit ClientTestTlsServer(const std::filesystem::path& folder);
  ~ClientTestTlsServer();
  ClientTestTlsServer(const ClientTestTlsServer&) = delete;
  ClientTestTlsServer& operator=(const ClientTestTlsServer&) = delete;

  const std::string& Port() const;
  const std::filesystem::path& Certificate() const;
  // The number of requests that the server could read.
  int Requests() const;

 private:
  void MakeCertificate();
  void Serve();

  std::filesystem::path certificate_;
  std::string port_;
  SSL_CTX* context_ = nullptr;
  BIO* listener_ = nullptr;
  std::atomic<bool> stop_ = false;
  std::atomic<int> requests_ = 0;
  std::thread thread_;
};

}  // namespace naim::client
