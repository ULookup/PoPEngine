// 将 etcd 候选身份绑定到 control_guard 的获取事务，由数据库时钟决定租约有效期。

#include "storage/tables/control_guard.h"

#include <charconv>
#include <stdexcept>
#include <string>

#include "storage/world_query.h"

namespace pop {

Id AcquireControlTerm(MYSQL& db, std::string_view holder,
                      Id candidate_revision) {
  constexpr std::string_view INSTANCE_CHARS =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-";
  if (holder.empty() || holder.size() > 96 ||
      holder.find_first_not_of(INSTANCE_CHARS) != std::string_view::npos ||
      !candidate_revision) {
    throw std::invalid_argument("invalid control candidate");
  }
  // 沿用原过程内的行锁和数据库时钟，获取与续订只存在一个提交点。
  const auto reply = ExecuteWorldScalar(
      db,
      "CALL pop_cluster_command('acquire', JSON_OBJECT('holder', ?, "
      "'candidate', CAST(? AS UNSIGNED), 'term', 0))",
      {holder, std::to_string(candidate_revision)});
  Id term = 0;
  const auto end = reply.data() + reply.size();
  const auto parsed = std::from_chars(reply.data(), end, term);
  if (parsed.ec != std::errc{} || parsed.ptr != end || !term) {
    throw std::runtime_error("world result has no valid control term");
  }
  return term;
}

}  // namespace pop
