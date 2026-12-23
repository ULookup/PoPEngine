// 世界主库控制查询。会话集群由 Platform 执行，纯集群模式沿用本地校验。
#pragma once

#include <yaml-cpp/yaml.h>

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "engine/scene/space_command.h"
#include "engine/session/character_store.h"
#include "space_checkpoint.pb.h"
#include "storage/world_query.h"
#include "tools/cluster/activation_guard.h"
#include "tools/cluster/world_store.h"

namespace pop::character_world {

// MySQL 的 UNHEX 在管理线程解出受限的恢复包，世界库保存的原交接号固定。
inline std::string ReadCarry(MYSQL& db, const std::string& operation) {
  auto bytes = ExecuteWorldScalar(db,
                                  "SELECT UNHEX(carry->>'$.image') FROM "
                                  "avatar_transfer WHERE transfer_id=?",
                                  {operation});
  checkpoint::AvatarCarry image;
  if (bytes.size() > 4096 || !image.ParseFromString(bytes) ||
      !image.character())
    throw std::runtime_error("invalid durable avatar image");
  return bytes;
}

// 每页重检本次承载，避免上次核验后继续按旧代次接管。
inline std::vector<AvatarMember> ReadPage(const AuthorityRead& query) {
  auto db = OpenWorldConnection();
  std::vector<AvatarMember> members;
  const auto page = YAML::Load(ExecuteWorldScalar(
      *db,
      "SELECT JSON_ARRAYAGG(JSON_ARRAY(character_id,session_epoch,"
      "spawn_x,spawn_y,spawn_z,avatar_owner_epoch,last_avatar_transfer)) "
      "FROM (SELECT character_id,session_epoch,spawn_x,spawn_y,spawn_z,"
      "avatar_owner_epoch,last_avatar_transfer FROM admission_seat WHERE "
      "space_id=? AND has_avatar AND character_id>? ORDER BY character_id "
      "LIMIT 32) p",
      {std::to_string(query.m_space), std::to_string(query.m_after)}));
  if (page.IsNull()) return members;
  for (const auto& row : page) {
    const Id id = row[0].as<Id>();
    AvatarMember member{.m_binding = {.m_entity = id,
                                      .m_generation = 1,
                                      .m_sessionEpoch = row[1].as<Id>()},
                        .m_position = {.m_x = row[2].as<float>(),
                                       .m_y = row[3].as<float>(),
                                       .m_z = row[4].as<float>()},
                        .m_avatarEpoch = row[5].as<Id>()};
    if (!row[6].IsNull())
      member.m_carry = ReadCarry(*db, row[6].as<std::string>());
    members.push_back(std::move(member));
  }
  return members;
}

// 独立查验交接阶段和当前承载。命令参数无法替换角色、出生点和快照。
inline AvatarMember TransferMember(const AuthorityRead& cmd) {
  const bool source = cmd.m_action == SpaceAction::DepartAvatar ||
                      cmd.m_action == SpaceAction::FinishDeparture;
  const bool committed = cmd.m_action == SpaceAction::ArriveAvatar ||
                         cmd.m_action == SpaceAction::FinishDeparture;
  auto db = OpenWorldConnection();
  const auto row = YAML::Load(ExecuteWorldScalar(
      *db,
      "SELECT (SELECT JSON_ARRAY(t.character_id,t.session_epoch,t.old_epoch,"
      "t.spawn_x,t.spawn_y,t.spawn_z) FROM avatar_transfer t JOIN space_guard "
      "g "
      "ON g.space_id=IF(?='1',t.source_space,t.target_space) WHERE "
      "t.transfer_id=? "
      "AND g.space_id=? AND g.worker_instance_id=? AND g.owner_epoch=? AND "
      "t.state=?)",
      {source ? "1" : "0", cmd.m_operation, std::to_string(cmd.m_space),
       cmd.m_instance, std::to_string(cmd.m_epoch),
       committed ? "COMMITTED" : (source ? "COPYING" : "PREPARING")}));
  if (!row.IsSequence()) throw std::runtime_error("avatar transfer fenced");
  AvatarMember member{.m_binding = {.m_entity = row[0].as<Id>(),
                                    .m_generation = 1,
                                    .m_sessionEpoch = row[1].as<Id>()},
                      .m_position = {.m_x = row[3].as<float>(),
                                     .m_y = row[4].as<float>(),
                                     .m_z = row[5].as<float>()},
                      .m_avatarEpoch = row[2].as<Id>() + (source ? 0 : 1)};
  if (cmd.m_action == SpaceAction::ArriveAvatar)
    member.m_carry = ReadCarry(*db, cmd.m_operation);
  return member;
}

// 先验证操作和所属代次。只向接管任务提供分页，换图只返回数据库确认的角色。
inline std::vector<AvatarMember> Read(const AuthorityRead& query) {
  if (!query.m_space || !query.m_epoch || query.m_instance.empty())
    throw std::invalid_argument("missing authority identity");
  switch (query.m_action) {
    case SpaceAction::Activate:
      CheckActivation(query.m_space, query.m_instance, query.m_epoch);
      if (query.m_members) return ReadPage(query);
      break;
    case SpaceAction::Freeze:
      CheckFreeze(query.m_space, query.m_instance, query.m_epoch,
                  query.m_operation);
      break;
    case SpaceAction::Resume:
      CheckResume(query.m_space, query.m_instance, query.m_epoch,
                  query.m_operation);
      break;
    case SpaceAction::InspectArrival:
    case SpaceAction::DepartAvatar:
    case SpaceAction::ArriveAvatar:
    case SpaceAction::FinishDeparture:
      return {TransferMember(query)};
    default:
      throw std::invalid_argument("unsupported authority query");
  }
  return {};
}

}  // namespace pop::character_world
