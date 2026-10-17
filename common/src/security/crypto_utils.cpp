#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sodium.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>

namespace naim {

namespace {

struct EvpPkeyDeleter {
  void operator()(EVP_PKEY* value) const { EVP_PKEY_free(value); }
};

struct EvpCipherContextDeleter {
  void operator()(EVP_CIPHER_CTX* value) const { EVP_CIPHER_CTX_free(value); }
};

using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpCipherContextPtr =
    std::unique_ptr<EVP_CIPHER_CTX, EvpCipherContextDeleter>;

std::once_flag g_crypto_init_once;
constexpr int kBase64Variant = sodium_base64_VARIANT_ORIGINAL;

void EnsureCrypto() {
  std::call_once(g_crypto_init_once, []() {
    if (sodium_init() < 0) {
      throw std::runtime_error("failed to initialize libsodium");
    }
  });
}

std::string EncodeBase64(const unsigned char* data, std::size_t size) {
  if (size == 0) {
    return {};
  }
  std::string out(sodium_base64_ENCODED_LEN(size, kBase64Variant), '\0');
  sodium_bin2base64(out.data(), out.size(), data, size, kBase64Variant);
  out.resize(std::strlen(out.c_str()));
  return out;
}

std::vector<unsigned char> DecodeBase64(const std::string& text, const std::string& label) {
  if (text.empty()) {
    return {};
  }
  std::vector<unsigned char> output(text.size(), 0);
  std::size_t actual_size = 0;
  if (sodium_base642bin(
          output.data(),
          output.size(),
          text.c_str(),
          text.size(),
          nullptr,
          &actual_size,
          nullptr,
          kBase64Variant) != 0) {
    throw std::runtime_error("failed to decode base64 " + label);
  }
  output.resize(actual_size);
  return output;
}

std::string ToHex(const unsigned char* data, std::size_t size) {
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (std::size_t index = 0; index < size; ++index) {
    out << std::setw(2) << static_cast<int>(data[index]);
  }
  return out.str();
}

std::vector<unsigned char> DecodeFixedSizeBase64(
    const std::string& text,
    const std::string& label,
    std::size_t expected_size) {
  auto bytes = DecodeBase64(text, label);
  if (bytes.size() != expected_size) {
    throw std::runtime_error(
        "invalid " + label + " size: expected " + std::to_string(expected_size) +
        " bytes, got " + std::to_string(bytes.size()));
  }
  return bytes;
}

const unsigned char* DataOrNull(const std::string& value) {
  return value.empty() ? nullptr
                       : reinterpret_cast<const unsigned char*>(value.data());
}

const unsigned char* DataOrNull(const std::vector<unsigned char>& value) {
  return value.empty() ? nullptr : value.data();
}

std::array<unsigned char, crypto_hash_sha256_BYTES> DeriveEnvelopeKey(
    const std::string& shared_secret_base64) {
  const auto secret = DecodeBase64(shared_secret_base64, "shared secret");
  std::array<unsigned char, crypto_hash_sha256_BYTES> key{};
  crypto_hash_sha256(key.data(), DataOrNull(secret), secret.size());
  return key;
}

std::vector<unsigned char> WrapRsaOaepSha256(
    const std::vector<unsigned char>& plaintext,
    EVP_PKEY* key,
    bool encrypt) {
  EVP_PKEY_CTX* context = EVP_PKEY_CTX_new(key, nullptr);
  if (context == nullptr) {
    throw std::runtime_error("failed to create RSA envelope context");
  }
  const bool initialized = encrypt ? EVP_PKEY_encrypt_init(context) > 0
                                   : EVP_PKEY_decrypt_init(context) > 0;
  if (!initialized ||
      EVP_PKEY_CTX_set_rsa_padding(context, RSA_PKCS1_OAEP_PADDING) <= 0 ||
      EVP_PKEY_CTX_set_rsa_oaep_md(context, EVP_sha256()) <= 0 ||
      EVP_PKEY_CTX_set_rsa_mgf1_md(context, EVP_sha256()) <= 0) {
    EVP_PKEY_CTX_free(context);
    throw std::runtime_error("failed to initialize RSA-OAEP-SHA256");
  }
  std::size_t output_size = 0;
  const int sized = encrypt
                        ? EVP_PKEY_encrypt(context, nullptr, &output_size,
                                           plaintext.data(), plaintext.size())
                        : EVP_PKEY_decrypt(context, nullptr, &output_size,
                                           plaintext.data(), plaintext.size());
  if (sized <= 0) {
    EVP_PKEY_CTX_free(context);
    throw std::runtime_error("failed to size RSA envelope output");
  }
  std::vector<unsigned char> output(output_size);
  const int completed =
      encrypt ? EVP_PKEY_encrypt(context, output.data(), &output_size,
                                 plaintext.data(), plaintext.size())
              : EVP_PKEY_decrypt(context, output.data(), &output_size,
                                 plaintext.data(), plaintext.size());
  EVP_PKEY_CTX_free(context);
  if (completed <= 0) {
    throw std::runtime_error("RSA envelope operation failed");
  }
  output.resize(output_size);
  return output;
}

EvpPkeyPtr ReadPemKey(const std::string& pem, bool private_key) {
  BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  if (bio == nullptr) {
    throw std::runtime_error("failed to allocate PEM reader");
  }
  EVP_PKEY* key = private_key
                      ? PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr)
                      : PEM_read_bio_PUBKEY(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  if (key == nullptr || EVP_PKEY_base_id(key) != EVP_PKEY_RSA) {
    if (key != nullptr) {
      EVP_PKEY_free(key);
    }
    throw std::runtime_error(private_key ? "invalid RSA private key PEM"
                                         : "invalid RSA public key PEM");
  }
  return EvpPkeyPtr(key);
}

}  // namespace

void InitializeCrypto() {
  EnsureCrypto();
}

SigningKeypair GenerateSigningKeypair() {
  EnsureCrypto();
  std::array<unsigned char, crypto_sign_PUBLICKEYBYTES> public_key{};
  std::array<unsigned char, crypto_sign_SECRETKEYBYTES> private_key{};
  if (crypto_sign_keypair(public_key.data(), private_key.data()) != 0) {
    throw std::runtime_error("failed to generate signing keypair");
  }
  return SigningKeypair{
      EncodeBase64(public_key.data(), public_key.size()),
      EncodeBase64(private_key.data(), private_key.size()),
  };
}

std::string DerivePublicKeyBase64(const std::string& private_key_base64) {
  EnsureCrypto();
  const auto private_key =
      DecodeFixedSizeBase64(private_key_base64, "private key", crypto_sign_SECRETKEYBYTES);
  std::array<unsigned char, crypto_sign_PUBLICKEYBYTES> public_key{};
  if (crypto_sign_ed25519_sk_to_pk(public_key.data(), private_key.data()) != 0) {
    throw std::runtime_error("failed to derive public key from private key");
  }
  return EncodeBase64(public_key.data(), public_key.size());
}

std::string ComputeKeyFingerprintHex(const std::string& public_key_base64) {
  EnsureCrypto();
  const auto public_key =
      DecodeFixedSizeBase64(public_key_base64, "public key", crypto_sign_PUBLICKEYBYTES);
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256(digest.data(), public_key.data(), public_key.size());
  return ToHex(digest.data(), digest.size());
}

std::string RandomTokenBase64(int byte_count) {
  EnsureCrypto();
  if (byte_count <= 0) {
    throw std::runtime_error("byte_count must be positive");
  }
  std::vector<unsigned char> bytes(static_cast<std::size_t>(byte_count));
  randombytes_buf(bytes.data(), bytes.size());
  return EncodeBase64(bytes.data(), bytes.size());
}

std::string EncodeBytesBase64(const std::vector<unsigned char>& bytes) {
  EnsureCrypto();
  return EncodeBase64(bytes.data(), bytes.size());
}

std::vector<unsigned char> DecodeBytesBase64(const std::string& text) {
  EnsureCrypto();
  return DecodeBase64(text, "bytes");
}

std::string ComputeSha256Hex(const std::string& value) {
  EnsureCrypto();
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256(
      digest.data(),
      DataOrNull(value),
      value.size());
  return ToHex(digest.data(), digest.size());
}

std::string ComputeFileSha256Hex(
    const std::string& path,
    const std::function<void(std::uintmax_t)>& progress) {
  EnsureCrypto();
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open file for sha256: " + path);
  }
  crypto_hash_sha256_state context;
  crypto_hash_sha256_init(&context);
  std::array<char, 1024 * 1024> buffer{};
  std::uintmax_t bytes = 0;
  if (progress) progress(bytes);
  while (input.good()) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto count = input.gcount();
    if (count > 0) {
      crypto_hash_sha256_update(
          &context,
          reinterpret_cast<const unsigned char*>(buffer.data()),
          static_cast<unsigned long long>(count));
      bytes += static_cast<std::uintmax_t>(count);
      if (progress) progress(bytes);
    }
  }
  if (!input.eof()) {
    throw std::runtime_error("failed to read file for sha256: " + path);
  }
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256_final(&context, digest.data());
  return ToHex(digest.data(), digest.size());
}

std::string HashPassword(const std::string& password) {
  EnsureCrypto();
  if (password.empty()) {
    throw std::runtime_error("password must not be empty");
  }
  std::string hash(crypto_pwhash_STRBYTES, '\0');
  if (crypto_pwhash_str(
          hash.data(),
          password.c_str(),
          password.size(),
          crypto_pwhash_OPSLIMIT_INTERACTIVE,
          crypto_pwhash_MEMLIMIT_INTERACTIVE) != 0) {
    throw std::runtime_error("failed to hash password");
  }
  hash.resize(std::strlen(hash.c_str()));
  return hash;
}

bool VerifyPasswordHash(
    const std::string& password,
    const std::string& password_hash) {
  EnsureCrypto();
  if (password.empty() || password_hash.empty()) {
    return false;
  }
  return crypto_pwhash_str_verify(
             password_hash.c_str(),
             password.c_str(),
             password.size()) == 0;
}

std::string SignDetachedBase64(
    const std::string& message,
    const std::string& private_key_base64) {
  EnsureCrypto();
  const auto private_key =
      DecodeFixedSizeBase64(private_key_base64, "private key", crypto_sign_SECRETKEYBYTES);
  std::array<unsigned char, crypto_sign_BYTES> signature{};
  unsigned long long signature_size = 0;
  if (crypto_sign_detached(
          signature.data(),
          &signature_size,
          DataOrNull(message),
          message.size(),
          private_key.data()) != 0) {
    throw std::runtime_error("failed to sign message");
  }
  return EncodeBase64(signature.data(), signature_size);
}

bool VerifyDetachedBase64(
    const std::string& message,
    const std::string& signature_base64,
    const std::string& public_key_base64) {
  EnsureCrypto();
  std::vector<unsigned char> public_key;
  std::vector<unsigned char> signature;
  try {
    public_key =
        DecodeFixedSizeBase64(public_key_base64, "public key", crypto_sign_PUBLICKEYBYTES);
    signature = DecodeFixedSizeBase64(signature_base64, "signature", crypto_sign_BYTES);
  } catch (const std::runtime_error&) {
    return false;
  }
  return crypto_sign_verify_detached(
             signature.data(),
             DataOrNull(message),
             message.size(),
             public_key.data()) == 0;
}

std::string SealForSigningPublicKeyBase64(
    const std::string& plaintext,
    const std::string& public_key_base64) {
  EnsureCrypto();
  const auto signing_key = DecodeFixedSizeBase64(
      public_key_base64, "public key", crypto_sign_PUBLICKEYBYTES);
  std::array<unsigned char, crypto_box_PUBLICKEYBYTES> encryption_key{};
  if (crypto_sign_ed25519_pk_to_curve25519(
          encryption_key.data(), signing_key.data()) != 0) {
    throw std::runtime_error("invalid host public key");
  }
  std::vector<unsigned char> ciphertext(
      plaintext.size() + crypto_box_SEALBYTES);
  if (crypto_box_seal(
          ciphertext.data(), DataOrNull(plaintext), plaintext.size(),
          encryption_key.data()) != 0) {
    throw std::runtime_error("failed to seal host credential");
  }
  return EncodeBase64(ciphertext.data(), ciphertext.size());
}

std::string OpenSealedWithSigningPrivateKeyBase64(
    const std::string& ciphertext_base64,
    const std::string& private_key_base64) {
  EnsureCrypto();
  const auto signing_key = DecodeFixedSizeBase64(
      private_key_base64, "private key", crypto_sign_SECRETKEYBYTES);
  const auto ciphertext = DecodeBase64(ciphertext_base64, "sealed credential");
  if (ciphertext.size() < crypto_box_SEALBYTES) {
    throw std::runtime_error("invalid sealed credential");
  }
  std::array<unsigned char, crypto_box_PUBLICKEYBYTES> public_key{};
  std::array<unsigned char, crypto_box_SECRETKEYBYTES> private_key{};
  if (crypto_sign_ed25519_sk_to_curve25519(
          private_key.data(), signing_key.data()) != 0 ||
      crypto_scalarmult_base(public_key.data(), private_key.data()) != 0) {
    throw std::runtime_error("invalid host private key");
  }
  std::vector<unsigned char> plaintext(ciphertext.size() - crypto_box_SEALBYTES);
  if (crypto_box_seal_open(
          plaintext.data(), ciphertext.data(), ciphertext.size(),
          public_key.data(), private_key.data()) != 0) {
    throw std::runtime_error("failed to open host credential");
  }
  return std::string(plaintext.begin(), plaintext.end());
}

EncryptedEnvelope EncryptEnvelopeBase64(
    const std::string& plaintext,
    const std::string& shared_secret_base64,
    const std::string& aad) {
  EnsureCrypto();
  const auto key = DeriveEnvelopeKey(shared_secret_base64);
  std::array<unsigned char, crypto_aead_chacha20poly1305_ietf_NPUBBYTES> nonce{};
  randombytes_buf(nonce.data(), nonce.size());

  std::vector<unsigned char> ciphertext(
      plaintext.size() + crypto_aead_chacha20poly1305_ietf_ABYTES);
  unsigned long long ciphertext_size = 0;
  if (crypto_aead_chacha20poly1305_ietf_encrypt(
          ciphertext.data(),
          &ciphertext_size,
          DataOrNull(plaintext),
          plaintext.size(),
          DataOrNull(aad),
          aad.size(),
          nullptr,
          nonce.data(),
          key.data()) != 0) {
    throw std::runtime_error("failed to encrypt envelope payload");
  }
  ciphertext.resize(static_cast<std::size_t>(ciphertext_size));

  return EncryptedEnvelope{
      EncodeBase64(nonce.data(), nonce.size()),
      EncodeBase64(ciphertext.data(), ciphertext.size()),
  };
}

std::string DecryptEnvelopeBase64(
    const EncryptedEnvelope& envelope,
    const std::string& shared_secret_base64,
    const std::string& aad) {
  EnsureCrypto();
  const auto key = DeriveEnvelopeKey(shared_secret_base64);
  const auto nonce = DecodeBase64(envelope.nonce_base64, "envelope nonce");
  const auto ciphertext = DecodeBase64(envelope.ciphertext_base64, "envelope ciphertext");
  if (nonce.size() != crypto_aead_chacha20poly1305_ietf_NPUBBYTES ||
      ciphertext.size() < crypto_aead_chacha20poly1305_ietf_ABYTES) {
    throw std::runtime_error("invalid encrypted envelope");
  }
  std::vector<unsigned char> plaintext(
      ciphertext.size() - crypto_aead_chacha20poly1305_ietf_ABYTES);
  unsigned long long plaintext_size = 0;
  if (crypto_aead_chacha20poly1305_ietf_decrypt(
          plaintext.data(),
          &plaintext_size,
          nullptr,
          ciphertext.data(),
          ciphertext.size(),
          DataOrNull(aad),
          aad.size(),
          nonce.data(),
          key.data()) != 0) {
    throw std::runtime_error("failed to verify encrypted envelope");
  }
  plaintext.resize(static_cast<std::size_t>(plaintext_size));
  return std::string(plaintext.begin(), plaintext.end());
}

PublicKeyEncryptedEnvelope EncryptForRsaPublicKeyPem(
    const std::string& plaintext,
    const std::string& public_key_pem,
    const std::string& aad) {
  EnsureCrypto();
  std::vector<unsigned char> key(32);
  std::vector<unsigned char> nonce(12);
  if (RAND_bytes(key.data(), static_cast<int>(key.size())) != 1 ||
      RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) {
    throw std::runtime_error("failed to generate installation envelope key");
  }
  auto public_key = ReadPemKey(public_key_pem, false);
  auto wrapped_key = WrapRsaOaepSha256(key, public_key.get(), true);

  EvpCipherContextPtr context(EVP_CIPHER_CTX_new());
  if (context == nullptr) {
    throw std::runtime_error("failed to allocate AES-GCM context");
  }
  std::vector<unsigned char> ciphertext(plaintext.size() + 16);
  std::vector<unsigned char> tag(16);
  int aad_written = 0;
  int written = 0;
  int tail = 0;
  const bool ok =
      EVP_EncryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
      EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_IVLEN,
                          static_cast<int>(nonce.size()), nullptr) == 1 &&
      EVP_EncryptInit_ex(context.get(), nullptr, nullptr, key.data(), nonce.data()) == 1 &&
      EVP_EncryptUpdate(context.get(), nullptr, &aad_written, DataOrNull(aad),
                        static_cast<int>(aad.size())) == 1 &&
      EVP_EncryptUpdate(
          context.get(), ciphertext.data(), &written,
          reinterpret_cast<const unsigned char*>(plaintext.data()),
          static_cast<int>(plaintext.size())) == 1 &&
      EVP_EncryptFinal_ex(context.get(), ciphertext.data() + written, &tail) == 1 &&
      EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_GET_TAG,
                          static_cast<int>(tag.size()), tag.data()) == 1;
  sodium_memzero(key.data(), key.size());
  if (!ok) {
    throw std::runtime_error("failed to encrypt installation envelope");
  }
  ciphertext.resize(static_cast<std::size_t>(written + tail));
  return PublicKeyEncryptedEnvelope{
      "rsa-oaep-sha256+a256gcm",
      EncodeBase64(wrapped_key.data(), wrapped_key.size()),
      EncodeBase64(nonce.data(), nonce.size()),
      EncodeBase64(ciphertext.data(), ciphertext.size()),
      EncodeBase64(tag.data(), tag.size()),
  };
}

std::string DecryptWithRsaPrivateKeyPem(
    const PublicKeyEncryptedEnvelope& envelope,
    const std::string& private_key_pem,
    const std::string& aad) {
  EnsureCrypto();
  if (envelope.algorithm != "rsa-oaep-sha256+a256gcm") {
    throw std::runtime_error("unsupported installation envelope algorithm");
  }
  auto wrapped_key = DecodeBase64(envelope.wrapped_key_base64, "wrapped key");
  auto nonce = DecodeBase64(envelope.nonce_base64, "AES-GCM nonce");
  auto ciphertext = DecodeBase64(envelope.ciphertext_base64, "AES-GCM ciphertext");
  auto tag = DecodeBase64(envelope.tag_base64, "AES-GCM tag");
  auto private_key = ReadPemKey(private_key_pem, true);
  auto key = WrapRsaOaepSha256(wrapped_key, private_key.get(), false);
  if (key.size() != 32 || nonce.size() != 12 || tag.size() != 16) {
    sodium_memzero(key.data(), key.size());
    throw std::runtime_error("invalid installation envelope dimensions");
  }
  EvpCipherContextPtr context(EVP_CIPHER_CTX_new());
  if (context == nullptr) {
    sodium_memzero(key.data(), key.size());
    throw std::runtime_error("failed to allocate AES-GCM context");
  }
  std::vector<unsigned char> plaintext(ciphertext.size());
  int aad_written = 0;
  int written = 0;
  int tail = 0;
  const bool initialized =
      EVP_DecryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) == 1 &&
      EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_IVLEN,
                          static_cast<int>(nonce.size()), nullptr) == 1 &&
      EVP_DecryptInit_ex(context.get(), nullptr, nullptr, key.data(), nonce.data()) == 1 &&
      EVP_DecryptUpdate(context.get(), nullptr, &aad_written, DataOrNull(aad),
                        static_cast<int>(aad.size())) == 1 &&
      EVP_DecryptUpdate(context.get(), plaintext.data(), &written, ciphertext.data(),
                        static_cast<int>(ciphertext.size())) == 1 &&
      EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_TAG,
                          static_cast<int>(tag.size()), tag.data()) == 1;
  const bool verified =
      initialized &&
      EVP_DecryptFinal_ex(context.get(), plaintext.data() + written, &tail) == 1;
  sodium_memzero(key.data(), key.size());
  if (!verified) {
    throw std::runtime_error("failed to verify installation envelope");
  }
  plaintext.resize(static_cast<std::size_t>(written + tail));
  return std::string(plaintext.begin(), plaintext.end());
}

}  // namespace naim
