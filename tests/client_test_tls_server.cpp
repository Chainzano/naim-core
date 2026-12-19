#include "client_test_tls_server.h"

#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <array>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace naim::client {

ClientTestTlsServer::ClientTestTlsServer(const std::filesystem::path& folder)
    : certificate_(folder / "server.pem"), context_(SSL_CTX_new(TLS_server_method())) {
  MakeCertificate();
  listener_ = BIO_new_accept("127.0.0.1:0");
  BIO_set_nbio_accept(listener_, 1);
  // The first call opens the port.
  if (BIO_do_accept(listener_) <= 0) {
    throw std::runtime_error("the TLS test server has no port");
  }
  port_ = BIO_get_accept_port(listener_);
  thread_ = std::thread([this] { Serve(); });
}

ClientTestTlsServer::~ClientTestTlsServer() {
  stop_ = true;
  thread_.join();
  BIO_free_all(listener_);
  SSL_CTX_free(context_);
}

const std::string& ClientTestTlsServer::Port() const { return port_; }

const std::filesystem::path& ClientTestTlsServer::Certificate() const { return certificate_; }

int ClientTestTlsServer::Requests() const { return requests_; }

void ClientTestTlsServer::MakeCertificate() {
  const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(EVP_EC_gen("P-256"),
                                                                EVP_PKEY_free);
  const std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), X509_free);
  X509_set_version(certificate.get(), 2);
  ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), 1);
  X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60);
  X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 3600);
  X509_set_pubkey(certificate.get(), key.get());
  auto* name = X509_get_subject_name(certificate.get());
  X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                             reinterpret_cast<const unsigned char*>("naim test"), -1, -1, 0);
  X509_set_issuer_name(certificate.get(), name);
  for (const auto& [kind, value] : {std::pair{NID_subject_alt_name, "IP:127.0.0.1"},
                                    std::pair{NID_basic_constraints, "critical,CA:TRUE"}}) {
    const std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> extension(
        X509V3_EXT_conf_nid(nullptr, nullptr, kind, value), X509_EXTENSION_free);
    X509_add_ext(certificate.get(), extension.get(), -1);
  }
  X509_sign(certificate.get(), key.get(), EVP_sha256());
  const std::unique_ptr<BIO, decltype(&BIO_free)> file(
      BIO_new_file(certificate_.string().c_str(), "w"), BIO_free);
  if (!file || PEM_write_bio_X509(file.get(), certificate.get()) != 1 ||
      SSL_CTX_use_certificate(context_, certificate.get()) != 1 ||
      SSL_CTX_use_PrivateKey(context_, key.get()) != 1) {
    throw std::runtime_error("the TLS test server has no certificate");
  }
}

void ClientTestTlsServer::Serve() {
  while (!stop_) {
    if (BIO_do_accept(listener_) <= 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      continue;
    }
    const std::unique_ptr<BIO, decltype(&BIO_free_all)> connection(
        BIO_push(BIO_new_ssl(context_, 0), BIO_pop(listener_)), BIO_free_all);
    std::string request;
    std::array<char, 4096> buffer;
    // A client that does not trust the certificate closes the connection.
    while (!request.ends_with("\r\n\r\n")) {
      const int length =
          BIO_read(connection.get(), buffer.data(), static_cast<int>(buffer.size()));
      if (length <= 0) {
        break;
      }
      request.append(buffer.data(), static_cast<std::size_t>(length));
    }
    if (request.ends_with("\r\n\r\n")) {
      ++requests_;
      constexpr std::string_view kAnswer =
          "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 2\r\n"
          "Connection: close\r\n\r\n{}";
      BIO_write(connection.get(), kAnswer.data(), static_cast<int>(kAnswer.size()));
      static_cast<void>(BIO_flush(connection.get()));
    }
  }
}

}  // namespace naim::client
