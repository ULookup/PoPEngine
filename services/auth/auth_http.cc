// 解析登录入口受限的 URL 表单，格式、口令和基础设施错误分别回复。
#include "services/auth/auth_http.h"

#include <charconv>
#include <optional>
#include <utility>

#include "services/auth/auth_backend.h"

namespace pop {
namespace {

// 严格解码表单值的加号和百分号，保留口令中的任意字节。
std::optional<std::string> DecodeFormValue(std::string_view value) {
  std::string decoded;
  decoded.reserve(value.size());
  for (std::size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '%') {
      if (value.size() - i < 3) return std::nullopt;
      unsigned byte = 0;
      const auto* begin = value.data() + i + 1;
      const auto parsed = std::from_chars(begin, begin + 2, byte, 16);
      if (parsed.ec != std::errc{} || parsed.ptr != begin + 2) {
        return std::nullopt;
      }
      decoded.push_back(static_cast<char>(byte));
      i += 2;
    } else {
      decoded.push_back(value[i] == '+' ? ' ' : value[i]);
    }
  }
  return decoded;
}

}  // namespace

unsigned IssueTicketForm(AuthBackend& backend, std::string_view form,
                         std::string& ticket) {
  std::uint64_t account = 0;
  std::optional<std::string> password;
  while (true) {
    const auto next = form.find('&');
    const auto field = form.substr(0, next);
    if (field.starts_with("account_id=") && !account) {
      const auto text = field.substr(11);
      const auto* end = text.data() + text.size();
      const auto parsed = std::from_chars(text.data(), end, account);
      if (parsed.ec != std::errc{} || parsed.ptr != end || !account) return 400;
    } else if (field.starts_with("password=") && !password) {
      password = DecodeFormValue(field.substr(9));
      if (!password || password->empty() || password->size() > 1024) return 400;
    } else {
      return 400;
    }
    if (next == form.npos) break;
    form.remove_prefix(next + 1);
  }
  if (!account || !password) return 400;
  auto result = backend.issue(account, *password);
  if (!result) return 401;
  ticket = std::move(*result);
  return 200;
}

}  // namespace pop
