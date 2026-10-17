#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace naim {

struct SigningKeypair {
  std::string public_key_base64;
  std::string private_key_base64;
};

struct EncryptedEnvelope {
  std::string nonce_base64;
  std::string ciphertext_base64;
};

struct PublicKeyEncryptedEnvelope {
  std::string algorithm = "rsa-oaep-sha256+a256gcm";
  std::string wrapped_key_base64;
  std::string nonce_base64;
  std::string ciphertext_base64;
  std::string tag_base64;
};

void InitializeCrypto();

SigningKeypair GenerateSigningKeypair();
std::string DerivePublicKeyBase64(const std::string& private_key_base64);
std::string ComputeKeyFingerprintHex(const std::string& public_key_base64);
std::string RandomTokenBase64(int byte_count = 32);
std::string EncodeBytesBase64(const std::vector<unsigned char>& bytes);
std::vector<unsigned char> DecodeBytesBase64(const std::string& text);
std::string ComputeSha256Hex(const std::string& value);
std::string ComputeFileSha256Hex(
    const std::string& path,
    const std::function<void(std::uintmax_t)>& progress = {});
std::string HashPassword(const std::string& password);
bool VerifyPasswordHash(
    const std::string& password,
    const std::string& password_hash);

std::string SignDetachedBase64(
    const std::string& message,
    const std::string& private_key_base64);

bool VerifyDetachedBase64(
    const std::string& message,
    const std::string& signature_base64,
    const std::string& public_key_base64);

std::string SealForSigningPublicKeyBase64(
    const std::string& plaintext,
    const std::string& public_key_base64);
std::string OpenSealedWithSigningPrivateKeyBase64(
    const std::string& ciphertext_base64,
    const std::string& private_key_base64);

EncryptedEnvelope EncryptEnvelopeBase64(
    const std::string& plaintext,
    const std::string& shared_secret_base64,
    const std::string& aad);

std::string DecryptEnvelopeBase64(
    const EncryptedEnvelope& envelope,
    const std::string& shared_secret_base64,
    const std::string& aad);

PublicKeyEncryptedEnvelope EncryptForRsaPublicKeyPem(
    const std::string& plaintext,
    const std::string& public_key_pem,
    const std::string& aad);

std::string DecryptWithRsaPrivateKeyPem(
    const PublicKeyEncryptedEnvelope& envelope,
    const std::string& private_key_pem,
    const std::string& aad);

}  // namespace naim
