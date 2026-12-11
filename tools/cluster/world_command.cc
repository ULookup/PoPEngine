// 将本地控制协议的 JSON 参数映射到逐表主库读取和跨表事务入口。

#include <cpprest/json.h>

#include <charconv>
#include <stdexcept>

#include "storage/session_mysql.h"
#include "storage/tables/control_guard.h"
#include "storage/tables/space_guard.h"
#include "storage/tables/space_release.h"
#include "storage/tables/space_transfer.h"
#include "storage/world_query.h"
#include "tools/cluster/store.h"
#include "tools/cluster/world_store.h"

namespace pop {
namespace {

// 控制消息可使用 JSON 整数或十进制整数文本。全程保留无符号 64 位精度。
Id UnsignedField(const web::json::value& message, const std::string& key) {
  const auto& field = message.at(key);
  if (field.is_number() && field.as_number().is_uint64()) {
    return field.as_number().to_uint64();
  }
  if (field.is_string()) {
    const auto& text = field.as_string();
    Id value = 0;
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec == std::errc{} && parsed.ptr == end) return value;
  }
  throw std::invalid_argument("invalid unsigned " + key);
}

}  // namespace

std::string WorldCommand(std::string_view command, const std::string& request) {
  if (command == "player_move" || command == "player_query" ||
      command == "player_drain") {
    const auto key =
        UnsignedField(web::json::value::parse(request), "character");
    const auto shards = std::stoull(ClusterEnv("POP_ASSET_PLAYER_SHARDS", "1"));
    if (!key || !shards) throw std::invalid_argument("invalid player shard");
    const auto prefix =
        shards == 1 ? std::string("POP_PLAYER_MYSQL_")
                    : "POP_PLAYER_" + std::to_string(key % shards) + "_MYSQL_";
    auto db = OpenSessionMysql(prefix);
    return ExecuteWorldScalar(*db, "CALL pop_move_player(?,?)",
                              {command.substr(7), request});
  }
  auto db = OpenWorldConnection();
  if (command.starts_with("avatar_")) {
    return ExecuteWorldScalar(*db, "CALL pop_avatar_transfer(?,?)",
                              {command.substr(7), request});
  }
  if (command == "acquire") {
    const auto body = web::json::value::parse(request);
    return std::to_string(AcquireControlTerm(*db, body.at("holder").as_string(),
                                             UnsignedField(body, "candidate")));
  }
  if (command == "transfer") {
    return ReadSpaceTransfer(
        *db, web::json::value::parse(request).at("transfer_id").as_string());
  }
  if (command == "owner" || command == "owners" ||
      command == "active_release") {
    const auto space_id =
        UnsignedField(web::json::value::parse(request), "space");
    if (command == "owner") return ReadSpaceOwner(*db, space_id);
    if (command == "owners") return ReadSpaceOwnerPage(*db, space_id);
    return ReadActiveSpaceRelease(*db, space_id);
  }
  return CallWorldProcedure(*db, command, request);
}

}  // namespace pop
