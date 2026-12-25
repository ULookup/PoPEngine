// 在控制线程和 Scene 之间移交已解析的管理请求与不可变恢复包。
#pragma once

#include <functional>
#include <future>
#include <memory>
#include <utility>

#include "engine/runtime/skill_budget.h"
#include "engine/scene/space_command.h"
#include "space_checkpoint.pb.h"

namespace pop {

// 控制通道持有一次请求，分片完成应用后通过 promise 唤醒序列化线程。
struct SpaceManagement {
  Id m_combatThrough = 0;      // 拍摄时本机战斗交付器已发布的上界。
  std::string m_initialWorld;  // 首次激活由控制线程取回的持久场景投影。
  SpaceCommand m_command;  // 已在调用线程准备的控制参数。
  std::shared_ptr<const checkpoint::SpaceImage> m_image;  // 输入或返回的状态。
  std::size_t m_bytes = 0;                   // 入队时固定的参数占用预算。
  std::promise<SpaceCommandResult> m_reply;  // 控制调用等待此结果。
  // 已受理技能将处理权交回调度器，不占用控制调用线程。
  std::function<void(SpaceCommandResult)> m_skill;
  TimePoint m_skillQueued{};       // 技能在所属场景邮箱内取得顺序的时刻。
  TimePoint m_skillDue{};          // 按本场时钟与同角色前序命令约束的执行时刻。
  SkillBudget::Permit m_permit{};  // 由邮箱在取出或取消时归还。

  // 在正常处理、过期和取消三者中由唯一的消息所有者完成。
  void complete(SpaceCommandResult result) {
    result.m_skillQueued = m_skillQueued;
    if (!m_skill) {
      m_reply.set_value(std::move(result));
      return;
    }
    auto done = std::move(m_skill);
    done(std::move(result));
  }
};

}  // namespace pop
