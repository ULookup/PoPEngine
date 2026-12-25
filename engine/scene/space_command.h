// 定义本机受信控制适配器在 Tick 边界申请的操作及返回结果。
#pragma once

#include <optional>
#include <string>
#include <vector>

#include "engine/core/types.h"
#include "godogs/foot_state.h"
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
  PrepareTruck,       // 仅本 Worker 的同分片双现场单车交接。
  CommitTruck,        // 共同决定已写入世界库。
  AbortTruck,         // 世界库明确拒绝。
  Mining,             // 可信作业资格检查和已提交的持有状态。
  CharacterPresence,  // 仅本机可信 Player 触发的人物控制变更。
  Resume,             // 交接持久取消后重新开放仍属本实例的原代次。
  Skill               // 技能现场裁定和权威结果安装，保持其他操作的日志编号。
};

// 只允许这两类单角色操作在步间唤醒并按 Control 顺序执行。
inline constexpr bool IsInterstepAction(SpaceAction action) {
  return action == SpaceAction::Skill || action == SpaceAction::Mining;
}

// 世界分片持久确认的地图成员，携带已提交的归属代次和可选换图状态。
struct AvatarMember {
  EntityBinding m_binding{};  // 角色实体及已登记的会话。
  Position m_position{};      // 进入该场时已获准的坐标，单位米。
  Id m_avatarEpoch = 1;       // 当前地图归属代次。
  std::string m_carry{};      // 源规则选定的 AvatarCarry 序列化值。
  std::int64_t m_lostUntil = 0;  // 只在已证明原承载退出时由 Platform 确认。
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
  Presence m_presence{};        // 可信人物状态变更。
  std::int64_t m_deadline = 0;  // 失联截止，Unix 毫秒。
  std::vector<AvatarMember> m_members{};  // 接管前从世界库读取的已入场角色。
  Id m_account = 0;  // 由受信会话填入，客户端意图中不允许指定身份。
  Tick m_commandTick = 0;   // 技能输入的目标步，原单重发时保持不变。
  unsigned m_commandMs = 0; // 距目标步边界的毫秒。
};

// 这次本机动作的完成结果，持久提交状态需要沿控制存储独立查询。
struct SpaceCommandResult {
  Id m_destinationEpoch = 0;   // 交接目标的承载版本。
  Position m_position{};       // 离场时冻结的实际脚底位置。
  FootState m_stance{};        // 离场时的朝向和静止姿态。
  bool m_ok = false;           // 已完成所请求的动作。
  std::string m_error{};       // 拒绝原因，超时报 unknown。
  Tick m_tick = 0;             // 执行动作的模拟步。
  Id m_epoch = 0;              // 本场已安装的承载代次。
  std::string m_checkpoint{};  // Checkpoint / Freeze 的完整可传输状态。
  Id m_rulesetId = 0;          // 本场的规则版本，空场为零。
  Id m_configId = 0;           // 与活动规则关联的配置版本。
  Id m_decisionSeq = 0;        // 当前已安装的发布水位。
  std::string m_offlineState{};  // 与合规离场坐标属于同一冻结点的私有生命存档。
  TimePoint m_skillQueued{};   // 本次投递进入技能邮箱的单调时刻。
  TimePoint m_skillInstant{};  // 本次场景处理的逻辑毫秒，查单不改变原动作时刻。
  unsigned m_skillMs = 0;      // 距本次场景处理步边界的毫秒。
};

}  // namespace pop
