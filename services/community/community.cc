// 在世界主库串行修改关系、频道权限和匹配预约。运行在 Platform 有界业务线程。
#include "services/community/community.h"

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <exception>
#include <string>

#include "community.pb.h"
#include "services/assets/repository.h"

namespace pop {
namespace {
// 可信 Gateway 为每次连接生成小写十六进制 UUID。
bool ValidConnection(std::string_view connection) {
  return connection.size() == 32 && std::ranges::all_of(connection, [](char c) {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

// 将数据库过程的可观察结果转成公开协议，已有请求可按首次标识重新查询。
void ReadResult(const YAML::Node& row, community::Result& result) {
  community::Status status;
  if (!community::Status_Parse(row["status"].as<std::string>(), &status)) {
    return;
  }
  result.set_status(status);
  result.set_reason(row["reason"].as<std::string>(""));
  result.set_state(row["state"].as<std::string>(""));
  result.set_group_id(row["group"].as<Id>(0));
  result.set_leader(row["leader"].as<Id>(0));
  result.set_members(row["members"].as<Id>(0));
  result.set_ticket_id(row["ticket"].as<Id>(0));
  result.set_match_id(row["match"].as<Id>(0));
  result.set_space_id(row["space"].as<Id>(0));
  result.set_message_id(row["message"].as<Id>(0));
  result.set_recipients(row["recipients"].as<Id>(0));
  for (const auto& group : row["invites"]) {
    result.add_invited_groups(group.as<Id>());
  }
  for (const auto& message : row["messages"]) {
    auto* out = result.add_messages();
    out->set_message_id(message["id"].as<Id>());
    out->set_sender(message["sender"].as<Id>());
    out->set_text(message["body"].as<std::string>());
  }
  std::sort(result.mutable_messages()->begin(),
            result.mutable_messages()->end(),
            [](const auto& lhs, const auto& rhs) {
              return lhs.message_id() < rhs.message_id();
            });
}
}  // namespace

void ExecuteCommunity(Id character, std::string_view connection,
                      const community::Command& command,
                      community::Result& result) {
  result.Clear();
  result.set_request_id(command.request_id());
  if (!character || !ValidConnection(connection) || !command.request_id() ||
      !community::Kind_IsValid(command.kind()) ||
      command.kind() == community::INVALID ||
      !community::GroupKind_IsValid(command.group_kind()) ||
      command.text().size() > 512) {
    result.set_status(community::REJECTED);
    result.set_reason("invalid_command");
    return;
  }
  try {
    const auto value = AssetScalar(
        AssetDomain::World, "CALL pop_community(?,?,?,?,?,?,?,?,?,?,?)",
        {std::to_string(character), connection,
         community::Kind_Name(command.kind()),
         std::to_string(command.request_id()),
         std::to_string(command.target_id()),
         community::GroupKind_Name(command.group_kind()),
         std::to_string(command.group_id()), std::to_string(command.queue_id()),
         std::to_string(command.ticket_id()), command.text(),
         std::to_string(command.ack_message())});
    ReadResult(YAML::Load(value), result);
  } catch (const std::exception&) {
    result.Clear();
    result.set_request_id(command.request_id());
    result.set_status(community::UNKNOWN);
    result.set_reason("retry_original_request");
  }
}

void DisconnectCommunity(Id character, std::string_view connection) {
  if (!character || !ValidConnection(connection)) return;
  AssetScalar(AssetDomain::World, "CALL pop_community_disconnect(?,?)",
              {std::to_string(character), connection});
}
}  // namespace pop
