// 验证 Auth 校验完整口令以及签发和消费两端使用同一个票据摘要。
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

#include "services/auth/credentials.h"

namespace {

// 测试账号的口令中含零字节；截断口令后须拒绝，损坏的数据库记录须报错。
void VerifyFullPassword() {
  const std::string stored =
      "$argon2id$v=19$m=64,t=2,p=1$dGVzdC1jcmVkZW50aWFscw$"
      "owPc3USpZoaoAxLR6y8mGOCt9B7xW3BaFXuT4+hUhHU";
  using namespace std::string_view_literals;
  if (!pop::VerifyAccountPassword(stored, "fixture\0suffix"sv)) {
    throw std::runtime_error("complete password rejected");
  }
  if (pop::VerifyAccountPassword(stored, "fixture")) {
    throw std::runtime_error("password prefix accepted");
  }
  try {
    pop::VerifyAccountPassword(stored + '\0' + "suffix", "fixture\0suffix"sv);
  } catch (const std::runtime_error&) {
    return;
  }
  throw std::runtime_error("damaged account record accepted");
}

// 消费时可重建相同键，含零字节票据末尾的差异也参与键计算。
void MatchIssuedTicket() {
  const auto issued = pop::GenerateLoginTicket();
  const auto stored = pop::DigestLoginTicket(issued);
  const auto next = pop::GenerateLoginTicket();
  if (pop::DigestLoginTicket(next) == stored) {
    throw std::runtime_error("successive issues reused a ticket key");
  }
  const auto presented = issued;
  if (pop::DigestLoginTicket(presented) != stored) {
    throw std::runtime_error("issued ticket digest changed on presentation");
  }
  pop::LoginTicket first{};
  auto second = first;
  second.back() = 1;
  if (pop::DigestLoginTicket(first) == pop::DigestLoginTicket(second)) {
    throw std::runtime_error("ticket lookup ignored trailing bytes");
  }
}

}  // namespace

// 运行凭据边界用例，错误只报告用例上下文。
int main() {
  try {
    VerifyFullPassword();
    MatchIssuedTicket();
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
