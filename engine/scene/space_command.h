// 定义本机受信控制适配器在 Tick 边界申请的操作及返回结果。
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "engine/core/types.h"
#include "engine/scene/map_config.h"
#include "engine/script/space_rules.h"

namespace pop {

// 适配器校验持久归属和发布决定后，才可以安装新权威或切换规则。
enum class SpaceAction {
  Checkpoint,         // 复制完整场景，序列化和上传在分片外执行。
  ConfirmCheckpoint,  // 记录已可从持久来源恢复的 Tick。
  Freeze,             // 封闭源代次的提交窗口并返回最终状态。
  Restore,            // 在只读目标暂存恢复包，成功后仍然只读。
  Activate,           // 开放已提交的新代次。
  ValidateRules,      // 在本场 VM 中验证候选规则及资源兼容性。
  SwitchRules,        // 在安全点安装已决定的兼容规则，延续脚本状态。
  InspectArrival,     // 校验目标出生位置与实体标识。
  DepartAvatar,       // 冻结并移出一个 Avatar，返回按游戏规则导出的快照。
  ArriveAvatar,       // 安装已持久提交的目标成员。
  FinishDeparture,    // 释放已提交交接的源快照。
  Resume              // 交接持久取消后重新开放仍属本实例的原代次。
};

// 世界分片持久确认的地图成员，携带已提交的归属代次和可选换图状态。
struct AvatarMember {
  EntityBinding m_binding{};  // 角色实体及已登记的会话。
  Position m_position{};      // 进入该场时已获准的坐标，单位米。
  Id m_avatarEpoch = 1;       // 当前地图归属代次。
  std::string m_carry{};      // 源规则选定的 AvatarCarry 序列化值。
};

// 一个受信管理命令。检查点是私有 SpaceImage 的 Protobuf 二进制。
struct SpaceCommand {
  SpaceAction m_action;                  // 请求的操作。
  Id m_epoch;                            // 本次动作的期望承载代次。
  std::string m_checkpoint{};            // Restore 的来源恢复包。
  std::optional<RulePackage> m_rules{};  // 分片外读取的规则与配置。
  Id m_decisionSeq = 0;                  // SwitchRules 的持久发布序号。
  std::string m_operation{};             // 单角色交接号。
  Tick m_checkpointTick = 0;             // 持久保存成功的检查点 Tick。
  bool m_reconcileMembers = false;  // 接管时以完整持久席位集排除已转出成员。
  std::vector<AvatarMember> m_members{};  // 接管前从世界库读取的已入场角色。
};

// 这次本机动作的完成结果，持久提交状态需要沿控制存储独立查询。
struct SpaceCommandResult {
  bool m_ok = false;           // 已完成所请求的动作。
  std::string m_error{};       // 拒绝原因，超时报 unknown。
  Tick m_tick = 0;             // 执行动作的模拟步。
  Id m_epoch = 0;              // 本场已安装的承载代次。
  std::string m_checkpoint{};  // Checkpoint / Freeze 的完整可传输状态。
  Id m_rulesetId = 0;          // 本场的规则版本，空场为零。
  Id m_configId = 0;           // 与活动规则关联的配置版本。
  Id m_decisionSeq = 0;        // 当前已安装的发布水位。
};

}  // namespace pop
