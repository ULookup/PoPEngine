// 实现 Auth 使用的 Argon2id 校验、随机票据生成与摘要计算。
#include "services/auth/credentials.h"

#include <argon2.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <stdexcept>

namespace pop {

bool VerifyAccountPassword(const std::string& encoded_hash,
                           std::string_view password) {
  // libargon2 按 C 字符串读取库内编码，避免损坏的记录被截断后仍通过。
  if (encoded_hash.find('\0') != std::string::npos) {
    throw std::runtime_error("invalid account password record");
  }
  const int result = argon2id_verify(encoded_hash.c_str(), password.data(),
                                     password.size());
  if (result == ARGON2_VERIFY_MISMATCH) {
    return false;
  }
  if (result != ARGON2_OK) {
    throw std::runtime_error("account password verification unavailable");
  }
  return true;
}

LoginTicket GenerateLoginTicket() {
  LoginTicket ticket;
  if (RAND_bytes(ticket.data(), ticket.size()) != 1) {
    throw std::runtime_error("login ticket randomness unavailable");
  }
  return ticket;
}

std::array<unsigned char, 32> DigestLoginTicket(const LoginTicket& ticket) {
  std::array<unsigned char, 32> digest;
  unsigned int size = 0;
  if (EVP_Digest(ticket.data(), ticket.size(), digest.data(), &size,
                 EVP_sha256(), nullptr) != 1 ||
      size != digest.size()) {
    throw std::runtime_error("login ticket digest unavailable");
  }
  return digest;
}

}  // namespace pop
