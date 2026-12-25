// 将可靠技能、作业和资产命令投递到角色分片，连接失效后由客户端按原请求恢复结果。
#include "engine/net/gateway_assets.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <utility>

#include "engine/net/observer_replication.h"
#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 网关没有场景邮箱配置。每个可信控制绑定的独立额度与开发场景 per_source 一致。
constexpr std::size_t GATEWAY_SKILLS_PER_BINDING = 4;

// 公网只允许表达真正的按下、松开和取消。明确拒绝夹带的 finish 等
// 额外字段，不让旧的逐段完成包转为又一次起手。
bool ReadCombatIntent(const std::string& bytes, wire::MiningRequest& intent) {
  wire::CombatIntent input;
  if (!input.ParseFromString(bytes)) return false;
  const auto size = input.ByteSizeLong();
  input.DiscardUnknownFields();
  if (!intent.ParseFromString(input.SerializeAsString()) ||
      input.ByteSizeLong() != size || !IsSkillOp(input.op()) ||
      !(input.request_id() & 1) || input.request_id() <= 1 ||
      input.request_id() >= std::numeric_limits<std::int64_t>::max() ||
      !input.life_id() || !input.intent_seq() ||
      !input.command_tick() || input.command_ms() >= TICK_STEP.count() ||
      !std::isfinite(input.hit_x()) || !std::isfinite(input.hit_y()) ||
      !std::isfinite(input.aim_pitch()))
    return false;
  if (input.intent_kind() == 1) return true;
  if (!input.parent_id() || input.parent_id() == input.request_id())
    return false;
  if (input.intent_kind() == 3) return true;
  return input.intent_kind() == 2 &&
         (input.op() == 31 || input.op() == 41 || input.op() == 42);
}

// 明确未交给 Worker 的尝试不影响同号曾经成功的裁定。
wire::SessionResult NotDispatched(const char* where, const char* reason) {
  wire::SessionResult result;
  result.mutable_mining()->set_reject_at(where);
  result.mutable_mining()->set_reason(reason);
  return result;
}

// 只有已认证本人能收到这些原因。重建期间收到的战斗操作不会延后至复活时执行。
wire::SessionResult BaselineRefusal(ObserverReplication::ControlState state) {
  using State = ObserverReplication::ControlState;
  if (state == State::DeathBaseline)
    return NotDispatched("gateway.baseline_death",
        "角色生命已归零，正在同步死亡状态。网关未转发本次操作，复活并恢复控制后请重新操作。");
  if (state == State::DeathPending)
    return NotDispatched("gateway.baseline_death_pending",
        "角色死亡判定正在结算。网关未转发本次操作，请等结算完成且角色存活并恢复控制后再操作。");
  return NotDispatched("gateway.baseline",
      "本人位置尚未确认。网关未转发本次操作，恢复控制后请重新操作。");
}

// 反制、闪避与库存请求可以并存。原号空回执结束客户端等待，不携带过期状态。
WireBytes RetiredView(Id request) {
  wire::MiningReply reply;
  reply.set_request_id(request);
  reply.set_ok(-1);
  return EncodeFrame(wire::MINING_RESULT, reply.SerializeAsString());
}

// 在业务连接的可靠流回送原事务提交时的结果。
void Reply(const SendFrame& send, Id request, const AssetResult& result,
           bool progress) {
  wire::AssetReceipt receipt;
  receipt.set_request_id(request);
  receipt.set_status(ToAssetStatus(result.m_code));
  receipt.set_operation_id(result.m_purchaseId);
  receipt.set_balance(result.m_balance);
  receipt.set_item_count(result.m_count);
  if (progress) receipt.set_progress(ToItemProgress(result.m_useProgress));
  send(EncodeFrame(progress ? wire::ITEM_USE_PROGRESS : wire::ASSET_RESULT,
                   receipt.SerializeAsString()),
       {});
}

// 请求在受理前过期或传输异常时不推断业务失败。
SendStatus SendMining(const SendFrame& send, const PresenceCall& call,
                      wire::SessionResult result, Id attempt = 0) {
  const bool combat = call.m_event == Presence::Skill;
  wire::MiningRequest original;
  if (combat || !result.has_mining()) original.ParseFromString(call.m_mining);
  if (!result.has_mining()) {
    auto* unknown = result.mutable_mining();
    unknown->set_request_id(call.m_request);
    unknown->set_op(original.op());
    unknown->set_ok(-1);
    if (combat) unknown->set_reject_at("gateway.rpc_unknown");
    unknown->set_reason("结果待确认，请用原单查询。");
  }
  if (combat) {
    auto* receipt = result.mutable_mining();
    receipt->set_request_id(call.m_request);
    receipt->set_op(original.op());
    receipt->set_parent_id(original.parent_id());
    receipt->set_intent_seq(original.intent_seq());
    receipt->set_movement_seq(original.movement_seq());
    receipt->set_attempt_id(attempt);
    if (!receipt->space_id()) receipt->set_space_id(call.m_space);
    if (!receipt->ok() && receipt->reject_at().empty())
      receipt->set_reject_at("scene.rules");
  }
  return send(EncodeFrame(combat ? wire::COMBAT_RECEIPT : wire::MINING_RESULT,
                          result.mining().SerializeAsString()), {});
}

}  // namespace

GatewayAssets::Dispatch::Dispatch(NetLimits limits, Channel channel,
                                  const char* trace)
    : m_trace(trace),
      m_limits(limits),
      m_snapshots(channel == Channel::Snapshot) {
  if (channel == Channel::Skill)
    m_skillBudget.emplace(limits.m_queueEntries, limits.m_queueBytes,
                          limits.m_maxConnections);
  if (m_trace) m_samples.reserve(32768);
  m_thread = std::jthread([this](std::stop_token stop) { run(stop); });
}

GatewayAssets::Dispatch::~Dispatch() {
  m_thread.request_stop();
  m_thread.join();
  std::unique_lock lock(m_mutex);
  // 停机后未发出的命令不再启动 RPC。已发出的仍由各自的完成回调归还。
  if (m_skillBudget) {
    for (auto& command : m_pending) m_skillBudget->release(command.m_permit);
  }
  m_wake.wait(lock, [&] { return !m_outstanding; });
  if (!m_trace) return;
  std::ofstream file(m_trace, std::ios::app);
  for (const auto& row : m_samples)
    file << row.m_character << '\t' << row.m_request << '\t' << row.m_op << '\t'
         << row.m_kind << '\t' << row.m_received << '\t' << row.m_sent << '\t'
         << row.m_queued << '\t' << row.m_ok << '\t' << row.m_bound << '\t'
         << row.m_dispatched << '\t' << row.m_returned << '\t'
         << row.m_channelReady << '\t' << row.m_intent << '\t'
         << row.m_attempt << '\t' << row.m_parent << '\n';
}

void GatewayAssets::Dispatch::submit(Command command) {
  {
    std::lock_guard lock(m_mutex);
    if (m_snapshots) {
      auto old = std::find_if(m_pending.begin(), m_pending.end(),
                              [&](const Command& earlier) {
        return earlier.binding() == command.binding();
      });
      if (old != m_pending.end()) {
        *old = std::move(command);
        return;
      }
    }
    bool admitted = false;
    if (command.m_realtime) {
      if (m_skillBudget) {
        command.m_permit = m_skillBudget->acquire(
            command.binding(), GATEWAY_SKILLS_PER_BINDING, GAMEPLAY_COMMAND_BYTES);
        admitted = static_cast<bool>(command.m_permit);
      } else {
        const auto occupied = m_pending.size() + m_active.size();
        admitted = occupied < m_limits.m_queueEntries &&
                   occupied < m_limits.m_queueBytes / GAMEPLAY_COMMAND_BYTES;
      }
    }
    if (admitted) {
      try {
        m_pending.push_back(std::move(command));
      } catch (...) {
        if (m_skillBudget) m_skillBudget->release(command.m_permit);
        throw;
      }
      m_wake.notify_all();
      return;
    }
  }
  wire::SessionResult failure;
  if (command.m_trade.m_event == Presence::Skill) {
    failure = command.m_realtime
        ? NotDispatched("gateway.queue", "网关战斗队列没有可用位置，本次未转发。")
        : NotDispatched("gateway.route", "当前连接没有战斗路由，本次未转发。");
  }
  respond(command, std::move(failure));
}

void GatewayAssets::Dispatch::run(std::stop_token stop) {
  for (;;) {
    std::shared_ptr<Command> command;
    {
      std::unique_lock lock(m_mutex);
      auto selected = m_pending.end();
      m_wake.wait(lock, stop, [&] {
        selected = std::find_if(m_pending.begin(), m_pending.end(),
                                [&](const Command& next) {
          return !m_active.contains(next.binding());
        });
        return selected != m_pending.end();
      });
      if (stop.stop_requested()) return;
      command = std::make_shared<Command>(std::move(*selected));
      m_pending.erase(selected);
      m_active.emplace(command->binding(), command.get());
      ++m_outstanding;
    }
    try {
      if (Clock::now() < command->m_deadline) {
        if (m_trace) {
          if (const auto ready = command->m_realtime->skillReady())
            command->m_channelReady = *ready ? 1 : 0;
          command->m_dispatched = Clock::now();
        }
        command->m_realtime->send(
            command->m_trade, command->m_deadline,
            [this, command] { decided(*command); },
            [this, command](wire::SessionResult result) {
              complete(*command, std::move(result));
            });
        continue;
      }
    } catch (const std::exception&) {
      complete(*command, {});  // 网络调用失败，无法证明远端未受理。
      continue;
    }
    complete(*command, command->m_trade.m_event == Presence::Skill
        ? NotDispatched("gateway.deadline", "网关等待时间超过限制，本次未转发。")
        : wire::SessionResult{});
  }
}

void GatewayAssets::Dispatch::decided(const Command& command) {
  std::lock_guard lock(m_mutex);
  const auto it = m_active.find(command.binding());
  if (it == m_active.end() || it->second != &command) return;
  // 场景已经按序收下这条命令。只让出派发资格，原额度保留到 RPC 完成。
  m_active.erase(it);
  m_wake.notify_all();
}

void GatewayAssets::Dispatch::respond(const Command& command,
                                      wire::SessionResult result) {
  const auto returned = m_trace ? Clock::now() : TimePoint{};
  const auto ok = result.has_mining() ? result.mining().ok() : -1;
  const auto status =
      SendMining(command.m_reply, command.m_trade, std::move(result),
                 command.m_attempt);
  if (!m_trace) return;
  const auto sent = Clock::now();
  const auto us = [](TimePoint at) {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               at.time_since_epoch())
        .count();
  };
  wire::MiningRequest intent;
  if (!intent.ParseFromString(command.m_trade.m_mining)) return;
  std::lock_guard lock(m_mutex);
  if (m_samples.size() == m_samples.capacity()) return;
  m_samples.push_back({command.character(), intent.request_id(), intent.op(),
                       intent.intent_kind(), us(command.m_received), us(sent),
                       status == SendStatus::Queued, ok, us(command.m_bound),
                       us(command.m_dispatched), us(returned),
                       command.m_channelReady, intent.intent_seq(),
                       command.m_attempt, intent.parent_id()});
}

void GatewayAssets::Dispatch::complete(Command& command,
                                       wire::SessionResult result) {
  try {
    respond(command, std::move(result));
  } catch (const std::exception&) {
    // 连接销毁或已不可用时仍归还名额。
  }
  std::lock_guard lock(m_mutex);
  const auto it = m_active.find(command.binding());
  if (it != m_active.end() && it->second == &command) m_active.erase(it);
  if (m_skillBudget) m_skillBudget->release(command.m_permit);
  --m_outstanding;
  m_wake.notify_all();
}

GatewayAssets::GatewayAssets(NetLimits limits,
                             std::shared_ptr<GatewaySessionService> service)
    : m_limits(limits), m_service(std::move(service)) {
  const bool enabled = FootEnabled() && std::getenv("GODOGS_MINING");
  if (enabled) {
    m_skills = std::make_unique<Dispatch>(
        limits, Dispatch::Channel::Skill, std::getenv("GODOGS_GATEWAY_TIMES"));
    m_views = std::make_unique<Dispatch>(limits, Dispatch::Channel::Snapshot);
    m_queries = std::make_unique<Dispatch>(limits, Dispatch::Channel::Query);
  }
  const std::size_t count = enabled ? BUSINESS_SEATS : 1;
  for (std::size_t i = 0; i < count; ++i)
    m_threads[i] = std::jthread([this, i](std::stop_token stop) { run(stop, i); });
}

GatewayAssets::~GatewayAssets() {
  // 先通知所有等待者，再由 jthread 逐个等待在途 RPC 退出。
  for (auto& thread : m_threads) thread.request_stop();
}

void GatewayAssets::submit(const wire::Envelope& frame,
                           const std::shared_ptr<GatewayPeer>& peer,
                           bool reliable, SendFrame reply) {
  const auto kind = frame.message_type();
  if (kind == wire::MINING_COMMAND || kind == wire::COMBAT_INTENT) {
    const auto received = Clock::now();
    const bool combat = kind == wire::COMBAT_INTENT;
    wire::MiningRequest intent;
    if (!FootEnabled() || !std::getenv("GODOGS_MINING") || !peer ||
        !reliable || !frame.receipt_id() ||
        frame.payload().size() > MAX_GAMEPLAY_PAYLOAD_BYTES)
      return;
    if (combat) {
      if (!ReadCombatIntent(frame.payload(), intent)) {
        PresenceCall invalid;
        invalid.m_event = Presence::Skill;
        invalid.m_request = intent.request_id();
        invalid.m_mining = intent.SerializeAsString();
        SendMining(reply, invalid,
                   NotDispatched("gateway.intent", "战斗意图不合法，本次未转发。"),
                   frame.receipt_id());
        return;
      }
    } else if (!intent.ParseFromString(frame.payload()) ||
               !intent.request_id() || IsSkillOp(intent.op()) ||
               intent.intent_kind() || intent.intent_seq() ||
               intent.parent_id() || intent.movement_seq() ||
               (intent.op() == 12 ? !intent.command_tick() ||
                                        intent.command_ms() >= TICK_STEP.count()
                                  : intent.command_tick() || intent.command_ms()) ||
               intent.op() < 0 || intent.op() == 20 || intent.op() == 29 ||
               intent.op() == 49 || intent.op() > 51 ||
               (intent.op() > 20 && !std::getenv("GODOGS_MARKET")) ||
               intent.amounts_size() > 4) {
      return;
    }
    PresenceCall call;
    std::shared_ptr<RealtimeEndpoint> target;
    const auto received_reply = reply;
    {
      std::lock_guard lock(peer->m_mutex);
      auto avatar = peer->m_avatar;
      if (!avatar || !peer->m_account || peer->m_revoked) return;
      call.m_event = combat ? Presence::Skill : Presence::Mining;
      target = avatar->m_realtime;
      call.m_account = peer->m_account;
      call.m_character = avatar->m_character;
      call.m_route = avatar->m_route;
      call.m_space = call.m_route.m_target.m_space;
      call.m_request = intent.request_id();
      call.m_mining = combat ? intent.SerializeAsString() : frame.payload();
      if (combat) {
        const auto state = avatar->m_observer->controlState();
        if (state != ObserverReplication::ControlState::Ready) {
          SendMining(reply, call, BaselineRefusal(state), frame.receipt_id());
          return;
        }
      }
      // BoundReply 先核实物理连接和 Avatar，再持同一把连接锁比较次序并发包。
      // 在途 op0 可先于新动作回包；若被超越，只舍弃展示结果，不中止已受理的事务。
      const auto sequence = ++peer->m_miningSequence;
      reply = [source = std::weak_ptr(peer), send = std::move(reply), sequence,
               snapshot = intent.op() == 0, request = call.m_request,
               realtime = call.m_event == Presence::Skill || intent.op() == 12](
                  WireBytes bytes, SendOptions options) {
        auto current = source.lock();
        if (!current) return SendStatus::Closed;
        if (snapshot && sequence < current->m_miningReplied) {
          const auto status = send(RetiredView(request), {});
          return status == SendStatus::Queued ? SendStatus::Merged : status;
        }
        if (snapshot) options.m_retired = RetiredView(request);
        options.m_realtime = realtime && sequence >= current->m_miningReplied;
        const auto status = send(std::move(bytes), std::move(options));
        if (status == SendStatus::Queued || status == SendStatus::Merged)
          current->m_miningReplied = std::max(current->m_miningReplied, sequence);
        return status;
      };
      reply = BoundReply(peer, avatar, std::move(reply));
    }
    // 收件通知直接回到原连接，不能推进业务回执序号或替换之前的快照。
    NotifyReceived(received_reply, frame);
    // 取消先于同连接随后的反制到达现场。
    const bool skill = call.m_event == Presence::Skill || intent.op() == 12;
    Command command{{},
                    call.m_space,
                    0,
                    false,
                    false,
                    Clock::now() + m_limits.m_timeout,
                    std::move(call),
                    std::move(reply),
                    std::move(target),
                    received,
                    Clock::now()};
    command.m_attempt = frame.receipt_id();
    if (skill || !intent.op()) {
      (skill ? m_skills : m_views)->submit(std::move(command));
      return;
    }
    if (intent.op() == 11) {
      m_queries->submit(std::move(command));
      return;
    }
    {
      std::lock_guard lock(m_mutex);
      if (m_pending.size() < m_limits.m_queueEntries &&
          m_pending.size() < m_limits.m_queueBytes / GAMEPLAY_COMMAND_BYTES) {
        m_pending.push_back(std::move(command));
        m_wake.notify_all();
        return;
      }
    }
    SendMining(command.m_reply, command.m_trade, {});
    return;
  }
  const bool query =
      kind == wire::PURCHASE_QUERY || kind == wire::ITEM_USE_QUERY;
  const bool use = kind == wire::ITEM_USE || kind == wire::ITEM_USE_QUERY;
  wire::AssetCommand input;
  if (!input.ParseFromString(frame.payload()) || !reliable ||
      !input.request_id() || !peer || (!query && !frame.receipt_id()) ||
      (query ? (input.product_id() || input.quantity())
             : (!input.product_id() || !input.quantity()))) {
    Reply(reply, input.request_id(), {AssetCode::Rejected}, query && use);
    return;
  }
  std::shared_ptr<GatewayAvatar> avatar;
  Id account;
  {
    std::lock_guard lock(peer->m_mutex);
    avatar = peer->m_avatar;
    account = peer->m_account;
    if (!avatar || !account || peer->m_revoked) {
      Reply(reply, input.request_id(), {AssetCode::Stale}, query && use);
      return;
    }
  }
  if (!query) NotifyReceived(reply, frame);
  if (use && !query && !avatar->m_route.m_durableEffects) {
    Reply(reply, input.request_id(), {AssetCode::Rejected}, query && use);
    return;
  }
  const auto& target = avatar->m_route.m_target;
  AssetRequest request{.m_account = account,
                       .m_character = avatar->m_character,
                       .m_sessionEpoch = target.m_binding.m_sessionEpoch,
                       .m_request = input.request_id(),
                       .m_product = input.product_id(),
                       .m_quantity = input.quantity()};
  {
    std::lock_guard lock(m_mutex);
    if (m_pending.size() >= m_limits.m_queueEntries ||
        m_pending.size() >= m_limits.m_queueBytes / sizeof(Command)) {
      Reply(reply, input.request_id(), {AssetCode::Busy}, query && use);
      return;
    }
    m_pending.push_back({request, target.m_space, target.m_binding.m_generation,
                         use, query, Clock::now() + m_limits.m_timeout,
                         {}, BoundReply(peer, avatar, std::move(reply))});
  }
  m_wake.notify_all();
}

void GatewayAssets::run(std::stop_token stop, std::size_t slot) {
  for (;;) {
    Command command{};
    {
      std::unique_lock lock(m_mutex);
      if (m_active[slot]) {
        m_active[slot] = 0;
        // 同角色下一笔业务已可启动。
        if (!m_pending.empty()) m_wake.notify_all();
      }
      auto selected = m_pending.end();
      m_wake.wait(lock, stop, [&] {
        selected = std::find_if(m_pending.begin(), m_pending.end(),
                                [&](const Command& candidate) {
          return std::find(m_active.begin(), m_active.end(),
                           candidate.character()) == m_active.end();
        });
        return selected != m_pending.end();
      });
      if (stop.stop_requested()) return;
      command = std::move(*selected);
      m_pending.erase(selected);
      m_active[slot] = command.character();
    }
    if (IsGameplayEvent(command.m_trade.m_event)) {
      wire::SessionResult result;
      try {
        if (Clock::now() < command.m_deadline)
          m_service->presence(command.m_trade, result);
      } catch (const std::exception&) {
        result.Clear();
      }
      SendMining(command.m_reply, command.m_trade, std::move(result));
      continue;
    }
    AssetResult result{AssetCode::Busy};
    if (Clock::now() < command.m_deadline) {
      try {
        result = m_service->asset(command.m_request, command.m_itemUse,
                                  command.m_query, command.m_space,
                                  command.m_generation);
      } catch (const std::exception&) {
        result = {AssetCode::Unknown};
      }
    }
    Reply(command.m_reply, command.m_request.m_request, result,
          command.m_query && command.m_itemUse);
  }
}

}  // namespace pop
