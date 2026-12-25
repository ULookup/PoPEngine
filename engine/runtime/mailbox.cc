// 按可信角色绑定和计划步接收连续输入，离散消息仍按通道预算和来源取件。
// 关停时为尚在队列中的控制请求返回取消结果。

#include "engine/runtime/mailbox.h"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "engine/core/log.h"
#include "engine/runtime/command_time.h"
#include "engine/scene/space_management.h"

namespace pop {
namespace {

// 根据消息实际携带的值选择队列，Inspect 使用控制通道。
Lane LaneOf(const Payload& payload) {
  if (std::holds_alternative<ControlInput>(payload) ||
      std::holds_alternative<CombatAction>(payload)) {
    return Lane::Input;
  }
  if (std::holds_alternative<WorkResult>(payload)) {
    return Lane::Result;
  }
  if (std::holds_alternative<Work>(payload)) {
    return Lane::Background;
  }
  const auto* admin = std::get_if<std::shared_ptr<SpaceManagement>>(&payload);
  if (admin && *admin && IsInterstepAction((*admin)->m_command.m_action)) {
    // 操作域兼容 Mining 的技能取消与后续反制共享实时名额。
    const auto& cmd = (*admin)->m_command;
    return cmd.m_action == SpaceAction::Skill || cmd.m_presence == Presence::Skill
               ? Lane::Skill
               : Lane::Mining;
  }
  return Lane::Control;
}

// 绑定、迁移与冻结在固定步切换控制权。检查点和查询不影响技能受理次序。
bool IsBarrier(const Payload& payload) {
  if (std::holds_alternative<BindEntity>(payload)) return true;
  const auto* admin = std::get_if<std::shared_ptr<SpaceManagement>>(&payload);
  if (!admin || !*admin) return false;
  const auto action = (*admin)->m_command.m_action;
  return !IsInterstepAction(action) && action != SpaceAction::Checkpoint &&
         action != SpaceAction::ConfirmCheckpoint &&
         action != SpaceAction::InspectArrival;
}

// 队列年龄从消息创建时算起。连续输入和离散动作还各有自己的截止时间。
bool Expired(const Message& message, Milliseconds age, TimePoint now) {
  auto* input = std::get_if<ControlInput>(&message.m_payload);
  auto* action = std::get_if<CombatAction>(&message.m_payload);
  return now - message.m_created >= age ||
         (input && now >= input->m_validUntil) ||
         (action && now >= action->m_validUntil);
}

}  // namespace

const char* Name(Admission admission) {
  switch (admission) {
    case Admission::Accepted:
      return "accepted";
    case Admission::Merged:
      return "merged";
    case Admission::Full:
      return "full";
    case Admission::Stale:
      return "stale";
    case Admission::Expired:
      return "expired";
    case Admission::Invalid:
      return "invalid";
    case Admission::Closed:
      return "closed";
    case Admission::UnknownSpace:
      return "unknown_space";
  }
  return "unknown";
}

WorkResult Compute(const Work& work) {
  if (const auto* query = std::get_if<ComputeFunction>(&work.m_compute)) {
    return {work.m_key, (*query)(work.m_snapshot)};
  }
  const auto& resource =
      std::get<std::shared_ptr<const ResourceQuery>>(work.m_compute);
  return {work.m_key, resource->compute(work.m_snapshot)};
}

void NotifyInput(const InputReply& reply, InputResult result,
                 Tick tick) noexcept {
  try {
    reply(result, tick);
  } catch (...) {
    LOG_ERROR("event=input_reply_failed status={} tick={}",
              static_cast<int>(result), tick);
  }
}

std::size_t Message::bytes() const {
  const auto base = sizeof(Message) + m_trace.capacity();
  if (const auto* input = std::get_if<ControlInput>(&m_payload)) {
    return base + input->m_state.capacity();
  }
  if (const auto* work = std::get_if<Work>(&m_payload)) {
    return base + work->m_snapshot.capacity();
  }
  if (const auto* result = std::get_if<WorkResult>(&m_payload)) {
    return base + result->m_output.capacity();
  }
  if (auto* request =
          std::get_if<std::shared_ptr<SpaceManagement>>(&m_payload)) {
    return base + (*request)->m_bytes;
  }
  return base;
}

Mailbox::Mailbox(Budgets budgets)
    : m_budgets(budgets),
      m_skills(budget(Lane::Skill).m_entries, budget(Lane::Skill).m_bytes) {}

const QueueBudget& Mailbox::budget(Lane lane) const {
  if (lane == Lane::Skill || lane == Lane::Mining) lane = Lane::Control;
  return m_budgets[static_cast<std::size_t>(lane)];
}

void Mailbox::setInputBindings(Id epoch, TimePoint next_tick,
                               std::span<const EntityBinding> bindings,
                               Tick next_input_tick) {
  std::vector<InputReply> stale;
  {
    std::lock_guard lock(m_locks[static_cast<std::size_t>(Lane::Input)]);
    if (m_closed) return;
    // 仅在绑定变动时更新。重复提交相同绑定必须保留在途输入和回执。
    std::map<Id, PendingInputs> next;
    for (const auto& binding : bindings) {
      if (!epoch || !binding.valid()) continue;
      const auto it = m_inputs.find(binding.m_entity);
      if (epoch == m_inputEpoch && it != m_inputs.end() &&
          it->second.m_binding == binding) {
        next.insert(m_inputs.extract(it));
      } else {
        next.emplace(binding.m_entity, PendingInputs{.m_binding = binding});
      }
    }
    for (auto& [id, pending] : m_inputs) {
      for (auto& sample : pending.m_items) {
        if (auto& reply = sample.m_message.m_inputReply; reply)
          stale.push_back(std::move(reply));
      }
    }
    m_inputs = std::move(next);
    m_inputEpoch = epoch;
    m_nextInput = next_tick;
    m_nextInputTick = next_input_tick;
  }
  for (const auto& reply : stale) NotifyInput(reply, InputResult::Stale, 0);
}

std::size_t Mailbox::skillAllowance(Id epoch, EntityBinding binding) const {
  std::lock_guard lock(m_locks[static_cast<std::size_t>(Lane::Input)]);
  const auto it = m_inputs.find(binding.m_entity);
  if (!epoch || epoch != m_inputEpoch || it == m_inputs.end() ||
      it->second.m_binding != binding)
    return 0;
  return budget(Lane::Skill).m_perSource;
}

TimePoint Mailbox::inputCutoff(TimePoint target) const {
  if (target <= m_nextInput) return m_nextInput;
  const auto elapsed = target - m_nextInput;
  const auto prior = m_nextInput + TICK_STEP * (elapsed / TICK_STEP);
  return target == prior ? prior : prior + TICK_STEP;
}

Admission Mailbox::post(Message message, std::optional<TimePoint> at) {
  // index 同时选中消息队列 items、统计 stats 和该通道的预算 budget。
  // 持锁期间一起修改队列和占用字节，保证并发投递看到一致的剩余容量。
  const auto lane = LaneOf(message.m_payload);
  auto index = static_cast<std::size_t>(lane);
  std::unique_lock lock(m_locks[index]);
  const auto now = at ? *at : Clock::now();
  auto& [items, stats] = m_queues[index];
  const auto& budget = this->budget(lane);

  // 所有拒绝分支同时累计总数与具体原因。
  auto reject = [&](Admission reason) {
    ++stats.m_rejected;
    ++stats.m_rejections[static_cast<std::size_t>(reason)];
    return reason;
  };

  if (m_closed) {
    return reject(Admission::Closed);
  }
  if (message.m_created > now) {
    return reject(Admission::Invalid);
  }
  // 离散动作的重试可能已在早先的 Tick 提交，交给 Scene 先查原终态。
  const auto* control = std::get_if<ControlInput>(&message.m_payload);
  if (now - message.m_created >= budget.m_age ||
      (control && now >= control->m_validUntil)) {
    return reject(Admission::Expired);
  }

  if (const auto* bind = std::get_if<BindEntity>(&message.m_payload);
      bind && !bind->m_binding.valid()) {
    return reject(Admission::Invalid);
  }
  if (const auto* request =
          std::get_if<std::shared_ptr<SpaceManagement>>(&message.m_payload);
      request && !*request) {
    return reject(Admission::Invalid);
  }
  if (const auto* work = std::get_if<Work>(&message.m_payload);
      work && !std::visit([](const auto& query) { return bool(query); },
                          work->m_compute)) {
    return reject(Admission::Invalid);
  }

  if (const auto* action = std::get_if<CombatAction>(&message.m_payload);
      action && (!action->m_binding.valid() || !action->m_requestId ||
                 !action->m_actionId || !action->m_ownerEpoch)) {
    return reject(Admission::Invalid);
  }
  if (auto* input = std::get_if<ControlInput>(&message.m_payload)) {
    if (!input->m_binding.valid() || input->m_seq == 0 ||
        input->m_commandMs >= TICK_STEP.count()) {
      return reject(Admission::Invalid);
    }
    if (!m_inputEpoch || input->m_ownerEpoch != m_inputEpoch)
      return reject(Admission::UnknownSpace);
    const auto it = m_inputs.find(input->m_binding.m_entity);
    if (it == m_inputs.end() || it->second.m_binding != input->m_binding)
      return reject(Admission::Stale);

    // 只匹配收件前后一个移动步内的目标，最早进入首个未读步。
    // 超出时间窗口或向上取整后已达截止点时按收件时刻安排，不延长有效期。
    const auto target = CommandTime(now, m_nextInput, m_nextInputTick,
                                    input->m_commandTick, input->m_commandMs);
    auto cutoff = inputCutoff(target);
    if (cutoff >= input->m_validUntil ||
        cutoff - message.m_created >= budget.m_age)
      cutoff = inputCutoff(now);

    // 客户端校时和数据报乱序都可能使帧号倒退。在同一绑定的已排队序号
    // 之间确定本条所属的步，避免较新的方向先执行又被较旧的输入覆盖。
    auto& pending = it->second;
    for (const auto& sample : pending.m_items) {
      const auto seq = std::get<ControlInput>(sample.m_message.m_payload).m_seq;
      if (input->m_seq == seq) return reject(Admission::Stale);
      cutoff = input->m_seq > seq ? std::max(cutoff, sample.m_cutoff)
                                  : std::min(cutoff, sample.m_cutoff);
    }

    // 同步骤中仅相同完整状态可在接收线程直接合并。方向、跳跃或许可
    // 不同时保留各自候选，由分片检查合法性后再决定哪些被替换。
    Message* replace = nullptr;
    for (auto& sample : pending.m_items) {
      if (sample.m_cutoff != cutoff) continue;
      auto& queued = sample.m_message;
      const auto& prev = std::get<ControlInput>(queued.m_payload);
      if (input->m_state != prev.m_state) continue;
      if (input->m_seq < prev.m_seq) return reject(Admission::Stale);
      if (input->m_validUntil >= prev.m_validUntil &&
          message.m_created >= queued.m_created) {
        replace = &queued;
      }
    }

    // 条数和字节分别约束每个受控角色。任何投递都不能为新实体开辟空间。
    const auto other_bytes =
        pending.m_bytes - (replace ? replace->bytes() : 0);
    if ((!replace && pending.m_items.size() >= budget.m_entries) ||
        message.bytes() > budget.m_bytes - other_bytes) {
      return reject(Admission::Full);
    }
    if (!replace) {
      pending.m_items.push_back({cutoff, std::move(message)});
      pending.m_bytes += pending.m_items.back().m_message.bytes();
      return Admission::Accepted;
    }
    auto reply = std::move(replace->m_inputReply);
    *replace = std::move(message);
    pending.m_bytes = other_bytes + replace->bytes();
    ++stats.m_merged;
    lock.unlock();
    if (reply) NotifyInput(reply, InputResult::Superseded, 0);
    return Admission::Merged;
  }

  if (auto* action = std::get_if<CombatAction>(&message.m_payload)) {
    const auto target = CommandTime(now, m_nextInput, m_nextInputTick,
                                    action->m_commandTick, action->m_commandMs);
    action->m_due = inputCutoff(target);
    if (action->m_due >= action->m_validUntil ||
        action->m_due - message.m_created >= budget.m_age)
      action->m_due = inputCutoff(now);
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
      const auto& prior = std::get<CombatAction>(it->m_payload);
      if (prior.m_binding == action->m_binding) {
        action->m_due = std::max(action->m_due, prior.m_due);
        break;
      }
    }
  }

  const auto bytes = message.bytes();
  SpaceManagement* skill = nullptr;
  auto position = items.end();
  if (lane == Lane::Skill) {
    skill = std::get<std::shared_ptr<SpaceManagement>>(message.m_payload).get();
    const auto& command = skill->m_command;
    const auto binding = command.m_members.size() == 1
                             ? command.m_members.front().m_binding
                             : EntityBinding{};
    // 每个场景独占此表。技能锁可短暂查询输入绑定，输入路径不反向取技能锁。
    std::size_t allowance = 0;
    skill->m_skillQueued = now;
    skill->m_skillDue = now;
    {
      std::lock_guard input_lock(m_locks[static_cast<std::size_t>(Lane::Input)]);
      const auto it = m_inputs.find(binding.m_entity);
      if (command.m_epoch && command.m_epoch == m_inputEpoch &&
          it != m_inputs.end() && it->second.m_binding == binding) {
        allowance = budget.m_perSource;
        skill->m_skillDue = CommandTime(now, m_nextInput, m_nextInputTick,
                                        command.m_commandTick, command.m_commandMs);
      }
    }
    // 只跨越其他来源的较晚指令。同一角色按可靠流顺序执行，撤回不能超越起手。
    while (position != items.begin()) {
      const auto& prior = *std::prev(position);
      const auto& earlier =
          *std::get<std::shared_ptr<SpaceManagement>>(prior.m_payload);
      if (earlier.m_skillDue <= skill->m_skillDue) break;
      if (prior.m_source == message.m_source) {
        skill->m_skillDue = earlier.m_skillDue;
        // 被同源前序钳制后，仍排在已经接收的同刻意图之后。
        while (position != items.end() &&
               std::get<std::shared_ptr<SpaceManagement>>(position->m_payload)
                       ->m_skillDue == skill->m_skillDue)
          ++position;
        break;
      }
      --position;
    }
    skill->m_permit = m_skills.acquire(
        {0, command.m_epoch, binding.m_entity, binding.m_generation,
         binding.m_sessionEpoch},
        allowance, bytes);
    if (!skill->m_permit) return reject(Admission::Full);
  } else if (items.size() >= budget.m_entries ||
             bytes > budget.m_bytes - stats.m_bytes) {
    return reject(Admission::Full);
  }

  try {
    items.insert(position, std::move(message));
  } catch (...) {
    if (skill) m_skills.release(skill->m_permit);
    throw;
  }
  if (lane == Lane::Control && IsBarrier(items.back().m_payload)) ++m_barriers;
  stats.m_bytes += bytes;
  stats.m_peak = std::max(stats.m_peak, items.size());
  return Admission::Accepted;
}

void Mailbox::takeInputs(std::vector<Delivery>& deliveries, TimePoint now,
                         TimePoint cutoff) {
  const auto age = budget(Lane::Input).m_age;
  auto& stats = m_queues[static_cast<std::size_t>(Lane::Input)].m_stats;
  m_nextInput = cutoff + TICK_STEP;
  if (m_inputEpoch) ++m_nextInputTick;
  for (auto& [id, pending] : m_inputs) {
    if (pending.m_items.empty()) continue;
    const auto first = deliveries.size();
    std::erase_if(pending.m_items, [&](InputSample& sample) {
      if (sample.m_cutoff > cutoff) return false;
      auto& message = sample.m_message;
      const bool expired = Expired(message, age, now);
      pending.m_bytes -= message.bytes();
      stats.m_expired += expired;
      deliveries.push_back({std::move(message), expired});
      return true;
    });
    // 本步先尝试仍有效的最大序号。更高序号可能没有驾驶许可，
    // 所以只有完成控制校验的场景分片可以淘汰不同状态的候选。
    if (deliveries.size() > first + 1) {
      std::sort(deliveries.begin() + first, deliveries.end(),
                [](const Delivery& a, const Delivery& b) {
                  if (a.m_expired != b.m_expired) return !a.m_expired;
                  return std::get<ControlInput>(a.m_message.m_payload).m_seq >
                         std::get<ControlInput>(b.m_message.m_payload).m_seq;
                });
    }
  }
}

bool Mailbox::available(std::unordered_set<Id>& blocked) const {
  // 只有整场控制、规则切换或交接需要全场等待。单角色的绑定与失联
  // 只约束其本人。来源由 Worker 从已认证命令中提取，不能由客户端指定。
  if (m_barriers.load()) {
    const auto control = static_cast<std::size_t>(Lane::Control);
    std::lock_guard control_lock(m_locks[control]);
    for (const auto& message : m_queues[control].m_items) {
      const auto& payload = message.m_payload;
      if (!IsBarrier(payload)) continue;
      if (auto* bind = std::get_if<BindEntity>(&payload)) {
        blocked.insert(bind->m_binding.m_entity);
        continue;
      }
      const auto& command =
          std::get<std::shared_ptr<SpaceManagement>>(payload)->m_command;
      if (command.m_action != SpaceAction::CharacterPresence ||
          command.m_members.size() != 1)
        return false;
      blocked.insert(command.m_members.front().m_binding.m_entity);
    }
  }

  return true;
}

std::optional<TimePoint> Mailbox::firstSkill(TimePoint now) const {
  const auto index = static_cast<std::size_t>(Lane::Skill);
  std::lock_guard lock(m_locks[index]);
  const auto& items = m_queues[index].m_items;
  std::unordered_set<Id> blocked;
  if (items.empty() || !available(blocked)) return {};
  auto wake = TimePoint::max();
  for (const auto& item : items) {
    if (blocked.contains(item.m_source)) continue;
    const auto& skill = *std::get<std::shared_ptr<SpaceManagement>>(item.m_payload);
    // 按目标时刻排序后，下一轮才可用的命令可能排在本轮已收到的命令前面。
    if (skill.m_skillQueued <= now) return std::min(wake, skill.m_skillDue);
    wake = std::min(wake, skill.m_skillQueued);
  }
  if (wake != TimePoint::max()) return wake;
  return {};
}

std::vector<Delivery> Mailbox::take(Lane lane, TimePoint now,
                                    TimePoint cutoff) {
  const auto index = static_cast<std::size_t>(lane);
  std::lock_guard lock(m_locks[index]);
  auto& [items, stats] = m_queues[index];
  const auto& budget = this->budget(lane);
  std::unordered_set<Id> blocked;
  if ((lane == Lane::Skill || lane == Lane::Mining) && !available(blocked))
    return {};

  // consumed 按来源记录本批已取条数，deliveries 持有交给调用者的消息。
  std::unordered_map<Id, std::size_t> consumed;
  std::vector<Delivery> deliveries;
  for (auto it = items.begin(); it != items.end();) {
    // 刷新请求按原来源配额分批，在下一个安全点继续。技能沿用独立预算。
    if (lane == Lane::Mining && deliveries.size() >= budget.m_perSource) break;
    SpaceManagement* skill = nullptr;
    if (lane == Lane::Skill) {
      skill = std::get<std::shared_ptr<SpaceManagement>>(it->m_payload).get();
      if (skill->m_skillDue > cutoff) break;
      if (skill->m_skillQueued > now) {
        ++it;
        continue;
      }
    }
    const auto* action = std::get_if<CombatAction>(&it->m_payload);
    const auto due = action ? action->m_due : it->m_created;
    if ((!skill && due > cutoff) || blocked.contains(it->m_source) ||
        consumed[it->m_source] >= budget.m_perSource) {
      ++it;
      continue;
    }

    // 即使已过期也交给消费者，以便控制请求能收到终态回执。
    bool expired = Expired(*it, budget.m_age, now);
    ++consumed[it->m_source];
    stats.m_expired += expired;
    stats.m_bytes -= it->bytes();
    if (skill) m_skills.release(skill->m_permit);
    if (lane == Lane::Control && IsBarrier(it->m_payload)) --m_barriers;
    deliveries.push_back({std::move(*it), expired});
    it = items.erase(it);
  }
  if (lane == Lane::Input) takeInputs(deliveries, now, cutoff);
  return deliveries;
}

bool Mailbox::hasSkill() const {
  const auto index = static_cast<std::size_t>(Lane::Skill);
  std::lock_guard lock(m_locks[index]);
  return !m_queues[index].m_items.empty();
}

QueueStats Mailbox::stats(Lane lane, TimePoint now) const {
  // 在持锁时给计数副本补上当前条数和最老年龄。
  const auto index = static_cast<std::size_t>(lane);
  std::lock_guard lock(m_locks[index]);
  const auto& queue = m_queues[index];
  auto stats = queue.m_stats;
  stats.m_entries = queue.m_items.size();
  if (lane == Lane::Input) {
    // 统计保留整个输入通道的可见总量，入队判断只看自身所属的额度。
    for (const auto& [id, pending] : m_inputs) {
      stats.m_entries += pending.m_items.size();
      stats.m_bytes += pending.m_bytes;
      for (const auto& sample : pending.m_items) {
        stats.m_oldestAge = std::max(
            stats.m_oldestAge, std::chrono::duration_cast<Milliseconds>(
                                   now - sample.m_message.m_created));
      }
    }
  }
  for (const auto& item : queue.m_items) {
    stats.m_oldestAge = std::max(
        stats.m_oldestAge,
        std::chrono::duration_cast<Milliseconds>(now - item.m_created));
  }
  return stats;
}

void Mailbox::close() {
  std::scoped_lock lock(m_locks[0], m_locks[1], m_locks[2], m_locks[3],
                        m_locks[4], m_locks[5]);
  m_closed = true;
}

std::size_t Mailbox::cancelRemaining() {
  std::vector<InputReply> replies;
  std::vector<std::shared_ptr<SpaceManagement>> commands;
  std::size_t cancelled = 0;  // 所有通道本次实际清除的消息总数。

  for (std::size_t index = 0; index < LANES; ++index) {
    std::lock_guard lock(m_locks[index]);
    auto& [items, stats] = m_queues[index];
    cancelled += items.size();
    if (index == static_cast<std::size_t>(Lane::Input)) {
      for (auto& [id, pending] : m_inputs) {
        cancelled += pending.m_items.size();
        for (auto& sample : pending.m_items) {
          if (auto& reply = sample.m_message.m_inputReply; reply)
            replies.push_back(std::move(reply));
        }
      }
      m_inputs.clear();
      m_inputEpoch = 0;
      m_nextInputTick = 0;
    }
    for (auto& item : items) {
      if (item.m_inputReply) {
        replies.push_back(std::move(item.m_inputReply));
      }
      if (auto* request = std::get_if<Inspect>(&item.m_payload)) {
        request->m_reply.set_value(RequestStatus::Cancelled);
      }
      if (auto* admin =
              std::get_if<std::shared_ptr<SpaceManagement>>(&item.m_payload)) {
        if (index == static_cast<std::size_t>(Lane::Skill))
          m_skills.release((*admin)->m_permit);
        commands.push_back(std::move(*admin));
      }
      if (auto* bind = std::get_if<BindEntity>(&item.m_payload)) {
        bind->m_reply.set_value(RequestStatus::Cancelled);
      }
    }

    items.clear();
    if (index == static_cast<std::size_t>(Lane::Control)) m_barriers = 0;
    stats.m_bytes = 0;
  }
  // 不在通道锁内唤醒调用方或回投已受理的技能。
  for (const auto& command : commands)
    command->complete({.m_error = "cancelled"});
  for (const auto& reply : replies) {
    NotifyInput(reply, InputResult::Cancelled, 0);
  }
  return cancelled;
}

}  // namespace pop
