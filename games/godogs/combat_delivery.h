// Scene 只在内存预留和发布裁定。持久化实现由 GameWorker 的会话服务装配。
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "engine/core/types.h"
#include "realtime.pb.h"

namespace pop {
namespace session {
class CharacterPresence;
}

// 仅指定场景时等待全场。指定角色时跨场跟踪本人，并覆盖所在场景的共享事件。
// 不知道角色所在场景时覆盖所有共享事件。两个字段都为零时等待全实例。
struct CombatScope {
  SpaceId m_space = 0;  // 涉及的场景号。
  Id m_character = 0;   // 受影响的角色号。
  bool m_criticalOnly = false;  // 复活只等待死亡和资产结果，跳过独立成长。
};

// 同刻参与结算的一项决定。提交前持有独立副本，调用者不必延长回包生命周期。
struct CombatMember {
  SpaceId m_space;               // 来源场景。
  Id m_epoch;                    // 来源场景写权代次。
  Id m_account;                  // 受理时账号。
  Id m_character;                // 出手角色，世界事件为零。
  Id m_session;                  // 原会话代次。
  wire::MiningRequest m_intent;  // 本段原单。
  wire::MiningReply m_reply;     // 场景裁定和回执。
};

// 由会话层提供的战斗交付接口。Scene 不调用任何文件或数据库接口。
class CombatPort {
 public:
  virtual ~CombatPort() = default;
  // 预留一个完整事件的位置，失败时场景不得修改相关状态。
  virtual bool reserve(bool growth) = 0;
  // 预留之后检查日志状态，持有名额并不代表磁盘仍然可写。
  virtual bool healthy() const = 0;
  // 同一时刻的决定一次移交给写线程，再按实际依赖分组。
  virtual void publishGroup(std::vector<CombatMember>& members) = 0;
  // 未使用的预留归还给本实例。
  virtual void release(bool growth) = 0;
  // 需要持久化的裁定按场景顺序写入日志，回包携带对应的确认序号。
  virtual void publish(bool growth, SpaceId space, Id epoch, Id account,
                       Id character, Id session,
                       const wire::MiningRequest& intent,
                       wire::MiningReply& reply) = 0;
  // 查内存原单。历史命中只标记冷查询，不在此处访问存储。
  virtual bool recall(Id who, const wire::MiningRequest& intent,
                      wire::MiningReply& reply) = 0;
  // 查单已由路由验证身份，不重做攻击。
  virtual bool query(Id who, Id request, wire::MiningReply& reply) = 0;
  // 短闪、格挡与拒绝只保存内存结果。
  virtual void remember(Id who, const wire::MiningRequest& intent,
                        const wire::MiningReply& reply) = 0;
  // 共享请求号空间中的非战斗单也参与重放保护。
  virtual void mark(Id who, Id request) = 0;
  // 在同一场景拍摄点读取已发布上界，不访问文件或平台。
  virtual Id published() const = 0;
  // 仅在恢复前由控制线程取得最新持久化的世界状态。
  virtual std::string recoverScene(SpaceId space, Id epoch) = 0;
  // 只等指定场景的必要事实已被可靠接管。失权或超时不得发布检查点。
  virtual bool recorded(SpaceId space, Id epoch, Id target,
                        TimePoint until) = 0;
  // 仅限控制或业务执行器等候既有决定，不得在权威线程调用。
  virtual bool drain(TimePoint until, CombatScope scope = {}) = 0;
};

// 只有监听器启停时替换。关闭期间由已有预留持有旧实例。
inline std::shared_ptr<CombatPort> g_combatPort;

// 场景在同一预定时刻先收齐所有关键决定，再共同发布给本地日志。
class CombatGroup {
 public:
  CombatGroup() = default;
  CombatGroup(const CombatGroup&) = delete;
  CombatGroup& operator=(const CombatGroup&) = delete;

  // 放弃提交时只退还尚未发布的名额。
  ~CombatGroup() {
    for (std::size_t i = 0; i < m_members.size(); ++i) m_port->release(false);
  }

  // 调用后每个成员的预留随日志批次回收。
  void commit() {
    if (m_members.empty()) return;
    m_port->publishGroup(m_members);
    m_members.clear();
    m_port.reset();
  }

 private:
  friend class CombatSlot;
  std::shared_ptr<CombatPort> m_port;   // 预留时的交付器。
  std::vector<CombatMember> m_members;  // 本次收齐的所有决定。
};

// 一个槽覆盖一次接触的所有目标。未产生新裁定的分支自动归还。
class CombatSlot {
 public:
  // 在发生副作用之前尝试预留。
  explicit CombatSlot(bool growth = false)
      : m_growth(growth), m_port(std::atomic_load(&g_combatPort)) {
    if (m_port && !m_port->reserve(growth)) m_port.reset();
  }
  CombatSlot(const CombatSlot&) = delete;
  CombatSlot& operator=(const CombatSlot&) = delete;
  CombatSlot(CombatSlot&&) noexcept = default;
  CombatSlot& operator=(CombatSlot&& other) noexcept {
    if (this != &other) {
      if (m_port) m_port->release(m_growth);
      m_growth = other.m_growth;
      m_port = std::move(other.m_port);
    }
    return *this;
  }
  ~CombatSlot() {
    if (m_port) m_port->release(m_growth);
  }
  // 预留是否成功。
  explicit operator bool() const { return m_port != nullptr; }
  // 起手后日志故障时，尚未发生的接触可以及时终止。
  bool healthy() const { return m_port && m_port->healthy(); }
  // 将预留所有权移交给顺序写入器。独立成长沿用单独队列。
  void publish(SpaceId space, Id epoch, Id account, Id character, Id session,
               const wire::MiningRequest& intent, wire::MiningReply& reply,
               CombatGroup* group = nullptr) {
    if (group && !m_growth) {
      group->m_members.push_back({.m_space = space,
                                  .m_epoch = epoch,
                                  .m_account = account,
                                  .m_character = character,
                                  .m_session = session,
                                  .m_intent = intent,
                                  .m_reply = reply});
      group->m_port = std::move(m_port);
      reply.clear_scene_facts();
      return;
    }
    m_port->publish(m_growth, space, epoch, account, character, session, intent,
                    reply);
    m_port.reset();
  }

 private:
  bool m_growth;                       // 独立熟练度记录由成长预算承担。
  std::shared_ptr<CombatPort> m_port;  // 仅在持有预留时非空。
};

// 仅允许核对过绑定的场景调用。
inline bool RecallCombat(Id who, const wire::MiningRequest& intent,
                         wire::MiningReply& reply) {
  auto port = std::atomic_load(&g_combatPort);
  return port && port->recall(who, intent, reply);
}

// 非持久动作不占用持久化队列。
inline void RememberCombat(Id who, const wire::MiningRequest& intent,
                           const wire::MiningReply& reply) {
  if (auto port = std::atomic_load(&g_combatPort)) port->remember(who, intent, reply);
}

// 同一角色查询既有回执。
inline bool QueryCombat(Id who, Id request, wire::MiningReply& reply) {
  auto port = std::atomic_load(&g_combatPort);
  return port && port->query(who, request, reply);
}

// 业务原单不可被当作新技能使用。
inline void RememberBusinessId(Id who, Id request) {
  if (auto port = std::atomic_load(&g_combatPort)) port->mark(who, request);
}

// 生命周期覆盖所有 Scene 和 Player 执行器，依赖的 Platform 通道最后释放。
class CombatDelivery final {
 public:
  // 开放 RPC 前独占日志目录、重放未应用记录并装入原单索引。
  explicit CombatDelivery(const std::string& instance);
  // 所有预留者退出后关闭交付，未确认事务留到下次启动恢复。
  ~CombatDelivery();
  CombatDelivery(const CombatDelivery&) = delete;
  CombatDelivery& operator=(const CombatDelivery&) = delete;
};

// 冻结或现场取证后由业务线程调用，等待指定范围内此前发布的裁定进入数据库。
inline bool DrainCombat(TimePoint until, CombatScope scope = {}) {
  auto owner = std::atomic_load(&g_combatPort);
  return !owner || owner->drain(until, scope);
}
// 立即回复普通命中，关键事件由后台通知。冷查询也不占用 Scene。
void FinishCombat(const session::CharacterPresence& call,
                  wire::MiningReply reply,
                  std::function<void(wire::SessionResult)> done,
                  TimePoint until);
}  // namespace pop
