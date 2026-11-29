// 为 Auth 校验持久账号口令并生成短期票据。调用方负责票据的存放与消费。
#pragma once

#include <array>
#include <string>
#include <string_view>

namespace pop {

// Auth 生成的 256 位随机票据，持有原文即可向认证入口申请消费。
using LoginTicket = std::array<unsigned char, 32>;

// 校验账号库提供的 Argon2id 编码。口令不匹配返回 false，编码或计算失败抛异常。
// 调用方在有界基础设施执行器上运行此计算，不能在网络或 Scene 线程执行。
bool VerifyAccountPassword(const std::string& encoded_hash,
                           std::string_view password);

// 从 OpenSSL 取足随机字节，随机源失败时抛异常，调用方不能签发该票据。
LoginTicket GenerateLoginTicket();

// 计算完整票据的 SHA-256 摘要，供签发和消费两端以相同键定位凭据。
std::array<unsigned char, 32> DigestLoginTicket(const LoginTicket& ticket);

}  // namespace pop
