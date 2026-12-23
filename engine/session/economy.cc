// Worker 在后台向 Platform 提交出生、死亡和道具决定，Scene 只交换有界值副本。
#include "engine/session/economy.h"

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "engine/core/log.h"
#include "engine/session/world_store.h"

namespace pop {
namespace {

// 一场只缓存配置 NPC 当前代次和一页决定，恢复游标由权威 Scene 提供。
class WorldSlot final : public SceneEconomy {
 public:
  // 初始只读，直到权威执行域公布承载代次。
  WorldSlot(SpaceId space, std::string instance)
      : m_space(space), m_instance(std::move(instance)) {}

  // 冻结和接管均清除旧结果，即使恢复时复用了相同数字的游标。
  void activate(Id epoch) override {
    std::lock_guard lock(m_mutex);
    if (m_ownerEpoch == epoch) return;
    m_ownerEpoch = epoch;
    ++m_revision;
    m_lives.clear();
    m_decisions.clear();
    m_pending.reset();
    m_proposal.reset();
    m_cursor.reset();
    m_caughtUp = false;
  }

  // 每个配置 NPC 独占一个槽，新世代替换旧世代。
  LifeState life(Id entity, Id generation, Id killer,
                 LifeReward reward) override {
    std::lock_guard lock(m_mutex);
    auto& entry = m_lives[entity];
    if (entry.m_generation != generation)
      entry = {.m_generation = generation, .m_reward = reward};
    if (killer && !entry.m_killer) {
      entry.m_killer = killer;
      entry.m_reward = reward;
    }
    if (entry.m_state == LifeState::Alive && entry.m_killer)
      return LifeState::Pending;
    return entry.m_state;
  }

  bool recovered(Id applied_sequence) const override {
    std::lock_guard lock(m_mutex);
    return m_cursor == applied_sequence && m_caughtUp;
  }

  // 恢复记录按权威提交序号逐条出队，待决请求在所有已有决定之后交付。
  std::optional<SceneItemEffect> nextEffect(Id applied_sequence) override {
    std::lock_guard lock(m_mutex);
    m_cursor = applied_sequence;
    while (!m_decisions.empty() &&
           m_decisions.front().m_sequence <= applied_sequence)
      m_decisions.pop_front();
    if (!m_decisions.empty()) return m_decisions.front();
    return m_caughtUp ? m_pending : std::nullopt;
  }

  // 选择完成后原样重试；结果未知时后台保留本决定。
  void decide(const SceneItemEffect& effect, bool apply,
              int after_health) override {
    std::lock_guard lock(m_mutex);
    // 恢复包中先建立的屏障优先于主库本页其他 PENDING，事务再次校验原激活。
    if (!m_proposal && !effect.m_operation.empty() && m_ownerEpoch)
      m_proposal = Proposal{effect.m_operation, apply, after_health};
  }

  // 仅由共享后台执行器调用。取快照后释放锁，迟到结果只写回同一代邮箱。
  void refresh() {
    session::EconomySync request;
    request.set_space(m_space);
    request.set_instance(m_instance);
    Id revision;
    Id entity = 0;
    Life entry;
    std::optional<Proposal> proposal;
    std::optional<Id> cursor;
    {
      std::lock_guard lock(m_mutex);
      if (!m_ownerEpoch) return;
      request.set_owner_epoch(m_ownerEpoch);
      revision = m_revision;
      auto it = m_lives.upper_bound(m_lastEntity);
      for (std::size_t i = 0; i < m_lives.size(); ++i) {
        if (it == m_lives.end()) it = m_lives.begin();
        if (it->second.m_state == LifeState::Pending ||
            (it->second.m_state == LifeState::Alive && it->second.m_killer)) {
          m_lastEntity = entity = it->first;
          entry = it->second;
          break;
        }
        ++it;
      }
      proposal = m_proposal;
      if (m_decisions.empty()) cursor = m_cursor;
    }

    if (!entity && !proposal && !cursor) return;
    if (entity) {
      auto* life = request.mutable_life();
      life->set_entity(entity);
      life->set_generation(entry.m_generation);
      life->set_life_id(entry.m_lifeId);
      if (!entry.m_lifeId.empty() && entry.m_reward.m_recipient) {
        life->set_recipient(entry.m_reward.m_recipient);
        life->set_item(entry.m_reward.m_item);
        life->set_quantity(entry.m_reward.m_quantity);
      }
    }
    if (proposal) {
      auto* decision = request.mutable_proposal();
      decision->set_operation(proposal->m_operation);
      decision->set_apply(proposal->m_apply);
      decision->set_health(proposal->m_health);
    }
    if (cursor) {
      request.set_read_page(true);
      request.set_after_sequence(*cursor);
    }
    const auto result = PlatformSyncEconomy(request);
    std::lock_guard lock(m_mutex);
    if (revision != m_revision) return;
    if (entity && !result.life_id().empty()) {
      const auto it = m_lives.find(entity);
      if (it != m_lives.end() &&
          it->second.m_generation == entry.m_generation) {
        it->second.m_state = result.dead() ? LifeState::Dead : LifeState::Alive;
        it->second.m_lifeId = result.life_id();
      }
    }
    if (proposal && result.effect_committed()) {
      m_proposal.reset();
      m_pending.reset();
    }
    if (!cursor || cursor != m_cursor || !m_decisions.empty()) return;
    if (!result.page_ready())
      throw std::runtime_error("world decisions unavailable");
    for (const auto& row : result.decisions())
      m_decisions.push_back(Effect(row));
    if (result.decisions_size() == 0) {
      m_caughtUp = true;
      if (!m_proposal)
        m_pending = result.has_pending()
                        ? std::optional(Effect(result.pending()))
                        : std::nullopt;
    } else {
      m_pending.reset();
    }
  }

  // 仅由后台执行器调用，按故障起止记录一次。
  void recordAvailability(bool available) {
    if (available == !m_unavailable) return;
    m_unavailable = !available;
    if (available) {
      LOG_INFO("event=world_settlement_resumed space={}", m_space);
    } else {
      LOG_ERROR("event=world_settlement_retry space={}", m_space);
    }
  }

 private:
  // 同一出生代次的待写快照；持久身份由世界主写端生成或恢复。
  struct Life {
    Id m_generation = 0;                     // NPC 的实体代次。
    LifeReward m_reward{};                   // 游戏定义的奖励。
    Id m_killer = 0;                         // 触发首次致死效果的实体。
    LifeState m_state = LifeState::Pending;  // 世界库确认的状态。
    std::string m_lifeId{};                  // 该出生的稳定 128 位身份。
  };
  // 依据同一屏障内的几何与角色状态算出的不可变道具决定。
  struct Proposal {
    std::string m_operation;  // 原始已扣道具的业务号。
    bool m_apply;             // 是否确定生效。
    int m_health;             // 生效后绝对生命值。
  };
  // 世界死亡和取消记录也带序号，只推进接收水位。
  static SceneItemEffect Effect(const session::EconomyRecord& row) {
    return {.m_operation = row.operation(),
            .m_character = row.character(),
            .m_generation = row.generation(),
            .m_item = row.item(),
            .m_quantity = row.quantity(),
            .m_sequence = row.sequence(),
            .m_afterHealth = row.health(),
            .m_apply = row.apply()};
  }

  mutable std::mutex m_mutex;                // 仅在交换内存状态时持有。
  const SpaceId m_space;                     // 所属场景。
  const std::string m_instance;              // 承载 Worker 的启动身份。
  Id m_ownerEpoch = 0;                       // 已激活的场景承载代次。
  Id m_revision = 0;                         // 每次启停递增，隔离迟到完成。
  std::map<Id, Life> m_lives;                // 每个经济 NPC 的当前生命周期。
  Id m_lastEntity = 0;                       // 后台轮转游标。
  std::optional<Id> m_cursor;                // 权威已安装的世界记录序号。
  std::deque<SceneItemEffect> m_decisions;   // Platform 分页返回的有序记录。
  std::optional<SceneItemEffect> m_pending;  // 下一笔待 Scene 处理的扣除。
  std::optional<Proposal> m_proposal;        // 目标屏障中固定的决定。
  bool m_caughtUp = false;                   // 本代首次从主写端追平恢复水位。
  bool m_unavailable = false;                // 后台执行器观测的上次故障状态。
};

// 同一进程内的经济地图共享后台线程，各次 RPC 有独立截止时间。
class WorldExecutor {
 public:
  // 工厂由 Worker 持有；回收线程以后各场才最终释放。
  WorldExecutor() : m_thread([this](std::stop_token stop) { run(stop); }) {}
  // 配置期登记一场的邮箱，运行线程持有当前一轮的只读列表副本。
  void add(const std::shared_ptr<WorldSlot>& slot) {
    std::lock_guard lock(m_mutex);
    m_slots.push_back(slot);
  }

 private:
  // 故障场留下原操作，在下轮向 Platform 查询；其余场继续推进。
  void run(std::stop_token stop) {
    std::unique_lock lock(m_mutex);
    while (!stop.stop_requested()) {
      auto slots = m_slots;
      lock.unlock();
      for (const auto& weak : slots) {
        if (stop.stop_requested()) break;
        if (auto slot = weak.lock()) {
          try {
            slot->refresh();
            slot->recordAvailability(true);
          } catch (const std::exception&) {
            slot->recordAvailability(false);
          }
        }
      }
      lock.lock();
      m_wake.wait_for(lock, stop, Milliseconds{100}, [] { return false; });
    }
  }
  std::mutex m_mutex;                             // 保护邮箱列表。
  std::condition_variable_any m_wake;             // 停机时立即结束轮询间隔。
  std::vector<std::weak_ptr<WorldSlot>> m_slots;  // Worker 配置的经济场。
  std::jthread m_thread;  // 独立于 Scene 和网络的 I/O 线程。
};

}  // namespace

SceneEconomyFactory CreateSceneEconomyFactory(std::string instance) {
  auto executor = std::make_shared<WorldExecutor>();
  return [executor, instance = std::move(instance)](SpaceId space) {
    auto slot = std::make_shared<WorldSlot>(space, instance);
    executor->add(slot);
    return slot;
  };
}

}  // namespace pop
