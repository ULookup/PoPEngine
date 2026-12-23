// 在独立线程上消费票据、取得 Player
// 授权并安装路由，随后发出可靠回执和首份基线。
#include "engine/net/gateway_admission.h"

#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <utility>

#include "engine/net/wire_frame.h"

namespace pop {
namespace {

// 物理连接身份由 Gateway 创建；客户端不能指定或沿用别的连接的标识。
std::string NewConnectionId() {
  std::array<unsigned char, 16> random{};
  if (RAND_bytes(random.data(), random.size()) != 1) {
    throw std::runtime_error("connection identity unavailable");
  }
  constexpr char HEX[] = "0123456789abcdef";
  std::string result(random.size() * 2, '0');
  for (std::size_t i = 0; i < random.size(); ++i) {
    result[i * 2] = HEX[random[i] >> 4];
    result[i * 2 + 1] = HEX[random[i] & 15];
  }
  return result;
}

// 公网状态只表示该申请的确定完成点，不暴露内部异常或认证凭据。
wire::SessionResultStatus WireStatus(SessionStatus status) {
  switch (status) {
    case SessionStatus::Ready:
      return wire::SESSION_READY;
    case SessionStatus::Busy:
      return wire::SESSION_BUSY;
    case SessionStatus::Retry:
      return wire::SESSION_RETRY;
    case SessionStatus::Rejected:
      return wire::SESSION_REJECTED;
    case SessionStatus::Unknown:
      return wire::SESSION_UNKNOWN;
  }
  return wire::SESSION_UNKNOWN;
}

// 在原物理连接上可靠回送。只有已安装的 Avatar 可对外公布会话代次。
void Reply(const SendFrame& send, Id request, SessionStatus status,
           const GatewayAvatar* avatar = nullptr, Tick tick = 0) {
  wire::SessionResult result;
  result.set_request_id(request);
  result.set_status(WireStatus(status));
  if (avatar) {
    const auto& target = avatar->m_route.m_target;
    result.set_character_id(avatar->m_character);
    result.set_space_id(target.m_space);
    result.set_entity_id(target.m_binding.m_entity);
    result.set_entity_generation(target.m_binding.m_generation);
    result.set_session_epoch(target.m_binding.m_sessionEpoch);
    result.set_server_tick(tick);
  }
  send(EncodeFrame(wire::SESSION_RESULT, result.SerializeAsString()), {});
}

}  // namespace

SendFrame BoundReply(const std::shared_ptr<GatewayPeer>& peer,
                     const std::shared_ptr<GatewayAvatar>& avatar,
                     SendFrame reply, bool input_receipt) {
  return [input_receipt, source = std::weak_ptr(peer),
          binding = std::weak_ptr(avatar),
          reply = std::move(reply)](WireBytes bytes, SendOptions options) {
    auto active = source.lock();
    auto expected = binding.lock();
    if (!active || !expected) {
      return SendStatus::Closed;
    }
    std::lock_guard lock(active->m_mutex);
    if ((!input_receipt && active->m_revoked) || active->m_avatar != expected) {
      return SendStatus::Closed;
    }
    return reply(std::move(bytes), std::move(options));
  };
}

GatewayAdmission::GatewayAdmission(
    const GatewayNetwork& config, NetLimits limits,
    std::shared_ptr<GatewaySessionService> service)
    : m_config(config),
      m_limits(limits),
      m_service(std::move(service)),
      m_thread([this](std::stop_token stop) { run(stop); }) {}

void GatewayAdmission::submit(const wire::Envelope& frame,
                              const std::shared_ptr<GatewayPeer>& peer,
                              bool reliable, SendFrame reply) {
  Command command{};
  command.m_operation = frame.message_type();
  command.m_deadline = Clock::now() + m_limits.m_timeout;
  command.m_peer = peer;
  command.m_reply = std::move(reply);
  bool valid = false;
  if (command.m_operation == wire::BIND_CONNECTION) {
    wire::BindConnection bind;
    valid = bind.ParseFromString(frame.payload()) && bind.ticket().size() == 32;
    command.m_request = bind.request_id();
    command.m_ticket = std::move(*bind.mutable_ticket());
  } else if (command.m_operation == wire::SELECT_CHARACTER) {
    wire::SelectCharacter input;
    valid = input.ParseFromString(frame.payload()) && input.character_id();
    command.m_request = input.request_id();
    command.m_character = input.character_id();
  } else {
    wire::EnterWorld enter;
    valid = enter.ParseFromString(frame.payload()) && enter.character_id() &&
            enter.space_id();
    command.m_request = enter.request_id();
    command.m_character = enter.character_id();
    command.m_space = enter.space_id();
    command.m_match = enter.match_id();
  }
  if (!reliable || !valid || !command.m_request) {
    Reply(command.m_reply, command.m_request, SessionStatus::Rejected);
    return;
  }

  std::lock_guard peer_lock(peer->m_mutex);
  if (peer->m_pending) {
    Reply(command.m_reply, command.m_request, SessionStatus::Busy);
    return;
  }
  const bool bind = command.m_operation == wire::BIND_CONNECTION;
  const bool valid_identity =
      bind ? peer->m_account == 0 : peer->m_account != 0;
  if (peer->m_revoked || !valid_identity ||
      (peer->m_selected && peer->m_selected != command.m_character)) {
    Reply(command.m_reply, command.m_request, SessionStatus::Rejected);
    return;
  }
  const auto bytes = sizeof(Command) + command.m_ticket.size();
  std::lock_guard lock(m_mutex);
  if (m_queue.size() >= m_limits.m_queueEntries ||
      bytes > m_limits.m_queueBytes - m_bytes) {
    Reply(command.m_reply, command.m_request, SessionStatus::Busy);
    return;
  }
  m_queue.push_back(std::move(command));
  m_bytes += bytes;
  peer->m_pending = true;
  m_wake.notify_one();
}

void GatewayAdmission::run(std::stop_token stop) {
  while (!stop.stop_requested()) {
    Command command;
    {
      std::unique_lock lock(m_mutex);
      const auto interval = FootEnabled() ? Milliseconds(30) : m_limits.m_timeout;
      m_wake.wait_for(lock, stop, interval,
                      [this] { return !m_queue.empty(); });
      if (stop.stop_requested()) {
        break;
      }
      if (!m_queue.empty()) {
        command = std::move(m_queue.front());
        m_bytes -= sizeof(Command) + command.m_ticket.size();
        m_queue.pop_front();
      }
    }
    if (FootEnabled()) {
      try {
        dispatchTruck();
        updatePresence();
      } catch (const std::exception&) {
        // 连接、角色分片短时不可用时，保留原路由与绝对截止供下次重试。
      }
    }
    collect(Clock::now());
    if (command.m_request) {
      try {
        process(command);
      } catch (const std::exception&) {
        if (auto peer = command.m_peer.lock()) {
          std::lock_guard lock(peer->m_mutex);
          peer->m_pending = false;
          Reply(command.m_reply, command.m_request, SessionStatus::Unknown);
        }
      }
    }
  }
}

void GatewayAdmission::process(const Command& command) {
  auto peer = command.m_peer.lock();
  if (!peer) {
    return;
  }
  if (Clock::now() >= command.m_deadline) {
    std::lock_guard lock(peer->m_mutex);
    peer->m_pending = false;
    Reply(command.m_reply, command.m_request, SessionStatus::Busy);
    return;
  }
  if (command.m_operation == wire::BIND_CONNECTION) {
    // 先生成连接身份，再消费短期票据，随机源不可用时没有消费副作用。
    auto identity = NewConnectionId();
    peer.reset();
    auto result = m_service->consume(command.m_ticket);
    if (auto active = command.m_peer.lock()) {
      std::lock_guard lock(active->m_mutex);
      if (result.m_status == SessionStatus::Ready) {
        if (result.m_account) {
          active->m_account = result.m_account;
          active->m_identity = std::move(identity);
        } else {
          result.m_status = SessionStatus::Unknown;
        }
      }
      active->m_pending = false;
      Reply(command.m_reply, command.m_request, result.m_status);
    }
    return;
  }

  // 单连接仅有一个在途流程，认证身份在其有效期内固定。
  Id account;
  std::string identity;
  {
    std::lock_guard lock(peer->m_mutex);
    if (peer->m_revoked) {
      peer->m_pending = false;
      Reply(command.m_reply, command.m_request, SessionStatus::Rejected);
      return;
    }
    account = peer->m_account;
    identity = peer->m_identity;
  }
  if (FootEnabled() && (command.m_operation == wire::LEAVE_WORLD ||
                        command.m_operation == wire::QUERY_LEAVE)) {
    const bool leave = command.m_operation == wire::LEAVE_WORLD;
    PresenceCall call{.m_event = Presence::Query,
                      .m_account = account,
                      .m_character = command.m_character,
                      .m_space = command.m_space,
                      .m_request = command.m_request};
    if (leave) {
      const auto it = m_watches.find(command.m_character);
      if (it == m_watches.end() || it->second.m_peer.lock() != peer ||
          it->second.m_call.m_space != command.m_space ||
          it->second.m_held || it->second.m_recovering ||
          (it->second.m_leaving &&
           it->second.m_call.m_request != command.m_request)) {
        std::lock_guard lock(peer->m_mutex);
        peer->m_pending = false;
        Reply(command.m_reply, command.m_request, SessionStatus::Rejected);
        return;
      }
      auto& watch = it->second;
      watch.m_leaving = true;
      watch.m_call.m_request = command.m_request;
      watch.m_call.m_event = Presence::Leave;
      call = watch.m_call;
    }
    wire::SessionResult result;
    m_service->presence(call, result);
    std::lock_guard lock(peer->m_mutex);
    if (leave && result.status() == wire::SESSION_READY &&
        result.leave_confirmed()) {
      peer->m_avatar.reset();
      peer->m_revoked = true;
      m_watches.erase(command.m_character);
      m_owners.erase(command.m_character);
    } else if (leave && result.status() == wire::SESSION_REJECTED) {
      m_watches.at(command.m_character).m_leaving = false;
    }
    peer->m_pending = false;
    command.m_reply(
        EncodeFrame(wire::SESSION_RESULT, result.SerializeAsString()), {});
    return;
  }
  std::int64_t retained = 0;
  if (FootEnabled() && command.m_operation == wire::RECONNECT) {
    // 不允许靠重复登录顶掉一条仍活着的连接。
    auto found = m_watches.find(command.m_character);
    if (found != m_watches.end()) {
      const auto& watch = found->second;
      retained = watch.m_call.m_deadline;
      if (watch.m_call.m_account != account ||
          watch.m_call.m_space != command.m_space || watch.m_leaving ||
          (!watch.m_held && watch.m_peer.lock() != peer) ||
          (retained && retained <= UnixMilliseconds())) {
        std::lock_guard lock(peer->m_mutex);
        peer->m_pending = false;
        Reply(command.m_reply, command.m_request, SessionStatus::Rejected);
        return;
      }
    } else {
      wire::SessionResult state;
      m_service->presence({.m_account = account,
                           .m_character = command.m_character,
                           .m_space = command.m_space,
                           .m_request = command.m_request}, state);
      retained = state.deadline_unix_ms();
      if (state.status() != wire::SESSION_READY || state.control() != 1 ||
          retained <= UnixMilliseconds()) {
        std::lock_guard lock(peer->m_mutex);
        peer->m_pending = false;
        Reply(command.m_reply, command.m_request, SessionStatus::Rejected);
        return;
      }
    }
  }
  peer.reset();
  if (command.m_operation == wire::SELECT_CHARACTER) {
    const auto [status, epoch] = m_service->select(account, command.m_character,
                                                   command.m_request, identity);
    if (auto active = command.m_peer.lock()) {
      std::lock_guard lock(active->m_mutex);
      wire::SessionResult result;
      result.set_status(WireStatus(status));
      result.set_request_id(command.m_request);
      if (status == SessionStatus::Ready && epoch) {
        active->m_selected = command.m_character;
        active->m_epoch = epoch;
        result.set_character_id(command.m_character);
        result.set_session_epoch(epoch);
      }
      active->m_pending = false;
      command.m_reply(
          EncodeFrame(wire::SESSION_RESULT, result.SerializeAsString()), {});
    }
    return;
  }
  const auto result = m_service->enter(
      account, command.m_request, command.m_character, command.m_space,
      identity, command.m_operation == wire::RECONNECT, command.m_match);
  auto status = result.m_status;
  if (status == SessionStatus::Ready) {
    const auto& route = result.m_route;
    if (!result.m_tick || route.m_target.m_space != command.m_space ||
        !route.m_target.m_binding.valid() || !route.m_ownerEpoch ||
        route.m_worker.empty() || route.m_endpoint.m_host.empty() ||
        !route.m_endpoint.m_port) {
      status = SessionStatus::Unknown;
    } else {
      if (FootEnabled()) {
        // 即便玩家在 gRPC 返回前关闭窗口，也要从这个已经生效的席位处理失联。
        m_watches[command.m_character] = {
            .m_call = {.m_account = account,
                       .m_character = command.m_character,
                       .m_space = command.m_space,
                       .m_request = command.m_request,
                       .m_route = route,
                       .m_deadline = retained},
            .m_peer = command.m_peer,
            .m_notify = command.m_reply,
            .m_recovering = retained > 0};
      }
      if (command.m_peer.expired()) return;
      auto link = linkFor(route);
      if (link && link->waitReady(Clock::now() + m_limits.m_timeout)) {
        install(command, result, std::move(link));
        return;
      }
      status = SessionStatus::Retry;
    }
  }
  if (auto active = command.m_peer.lock()) {
    std::lock_guard lock(active->m_mutex);
    active->m_pending = false;
    Reply(command.m_reply, command.m_request, status);
  }
}

void GatewayAdmission::install(const Command& command,
                               const EnterResult& result,
                               std::shared_ptr<GatewayWorkerLink> link) {
  auto peer = command.m_peer.lock();
  if (!peer) {
    return;
  }
  auto& owner = m_owners[command.m_character];
  const auto& route = result.m_route;
  if (auto old = owner.lock(); old && old != peer) {
    std::lock_guard old_lock(old->m_mutex);
    if (old->m_avatar &&
        old->m_avatar->m_route.m_target.m_binding.m_sessionEpoch >=
            route.m_target.m_binding.m_sessionEpoch) {
      std::lock_guard peer_lock(peer->m_mutex);
      peer->m_pending = false;
      Reply(command.m_reply, command.m_request, SessionStatus::Rejected);
      return;
    }
    // 保留旧输入路由直至断线，Scene 在提交端以旧代次拒绝它的在途输入。
    old->m_revoked = true;
  }

  std::shared_ptr<GatewayAvatar> avatar;
  {
    std::lock_guard lock(peer->m_mutex);
    peer->m_pending = false;
    if (auto installed = peer->m_avatar;
        installed &&
        installed->m_route.m_target.m_binding == route.m_target.m_binding &&
        installed->m_route.m_target.m_space == route.m_target.m_space &&
        installed->m_route.m_ownerEpoch == route.m_ownerEpoch &&
        installed->m_link == link) {
      Reply(command.m_reply, command.m_request, SessionStatus::Ready,
            installed.get(), result.m_tick);
      return;
    }
    avatar = std::make_shared<GatewayAvatar>(GatewayAvatar{
        .m_character = command.m_character,
        .m_route = route,
        .m_link = std::move(link),
        .m_observer =
            std::make_shared<ObserverReplication>(route.m_target.m_binding),
        .m_realtime = result.m_realtime});
    peer->m_selected = command.m_character;
    peer->m_epoch = route.m_target.m_binding.m_sessionEpoch;
    peer->m_avatar = avatar;
    owner = peer;
    Reply(command.m_reply, command.m_request, SessionStatus::Ready,
          avatar.get(), result.m_tick);
  }
  avatar->m_link->states().replicate(
      {.m_queryId = command.m_request, .m_feedback = {}}, avatar->m_route,
      avatar->m_observer, BoundReply(peer, avatar, command.m_reply));
}

std::shared_ptr<GatewayWorkerLink> GatewayAdmission::linkFor(
    const SceneRoute& route) {
  auto key = std::make_tuple(route.m_worker, route.m_endpoint.m_host,
                             route.m_endpoint.m_port);
  auto it = m_links.find(key);
  if (it == m_links.end()) {
    if (m_links.size() >= m_limits.m_maxConnections) {
      // 优先为新权威复用最近空出的配额，无空闲通道时由原入场号重试。
      auto idle =
          std::find_if(m_links.begin(), m_links.end(), [](const auto& entry) {
            return entry.second.m_link.use_count() == 1;
          });
      if (idle == m_links.end()) {
        return {};
      }
      m_links.erase(idle);
    }
    auto config = m_config;
    config.m_scene = route.m_endpoint;
    it = m_links
             .emplace(std::move(key),
                      WorkerEntry{
                          std::make_shared<GatewayWorkerLink>(config, m_limits),
                          Clock::now()})
             .first;
  }
  it->second.m_lastUse = Clock::now();
  return it->second.m_link;
}

void GatewayAdmission::dispatchTruck() {
  const auto* folder = std::getenv("GODOGS_TRIPS");
  if (!folder || Clock::now() < m_nextDispatch) return;
  m_nextDispatch = Clock::now() + Milliseconds(200);
  const std::filesystem::path root(folder);
  Id xid{}, driver{};
  if (!(std::ifstream(root / "dispatch") >> xid >> driver) || !xid) return;
  const auto finish = [&](const std::string& note) {
    std::ofstream(root / "outcome.tmp") << xid << " " << note << "\n";
    std::filesystem::rename(root / "outcome.tmp", root / "outcome");
    std::filesystem::remove(root / "dispatch");
  };
  auto it = m_watches.find(driver);
  if (it == m_watches.end() || it->second.m_held ||
      it->second.m_recovering || it->second.m_leaving) {
    finish("driver-unavailable");
    return;
  }
  auto call = it->second.m_call;
  call.m_event = Presence::Transfer;
  call.m_request = xid;
  wire::SessionResult result;
  m_service->presence(call, result);
  if (result.status() == wire::SESSION_REJECTED) {
    finish("refused");
    return;
  }
  if (result.status() != wire::SESSION_READY || !result.has_handoff()) return;
  const auto& car = result.handoff();
  const auto payload = EncodeFrame(wire::VEHICLE_HANDOFF, car.SerializeAsString());
  for (const auto who : car.occupants()) {
    if (!who || !m_watches.contains(who)) continue;
    auto& watch = m_watches.at(who);
    auto& route = watch.m_call.m_route;
    watch.m_call.m_space = route.m_target.m_space = result.space_id();
    route.m_ownerEpoch = result.destination_epoch();
    watch.m_load = std::make_shared<std::atomic<Watch::Load>>(Watch::Load::Pending);
    watch.m_retry = {};
    if (auto peer = watch.m_peer.lock()) {
      std::lock_guard lock(peer->m_mutex);
      if (!peer->m_avatar) continue;
      auto link = peer->m_avatar->m_link;
      peer->m_avatar = std::make_shared<GatewayAvatar>(GatewayAvatar{
          .m_character = who, .m_route = route, .m_link = std::move(link),
          .m_observer = std::make_shared<ObserverReplication>(route.m_target.m_binding),
          .m_realtime = peer->m_avatar->m_realtime});
      // 仅更换观察基线，连接未中断，不启动异常留场或延长截止。
      watch.m_notify(payload, {});
    }
  }
  finish("committed space=" + std::to_string(car.space_id()) +
         " truck=" + std::to_string(car.vehicle_id()) +
         " cargo=" + std::to_string(car.cargo_id()));
}

void GatewayAdmission::loadActor(Watch& watch,
                                  const std::shared_ptr<GatewayPeer>& peer) {
  const auto now = Clock::now();
  if (watch.m_load->load() != Watch::Load::Pending || now < watch.m_retry)
    return;
  std::shared_ptr<RealtimeEndpoint> endpoint;
  {
    std::lock_guard lock(peer->m_mutex);
    if (!peer->m_avatar || peer->m_revoked) return;
    endpoint = peer->m_avatar->m_realtime;
  }
  if (!endpoint) return;

  // 复用 Worker 的初次视图装配。异步返回，不让其他玩家排队等这个角色。
  auto call = watch.m_call;
  call.m_event = Presence::Mining;
  wire::MiningRequest view;
  view.set_request_id(call.m_request);
  call.m_mining = view.SerializeAsString();
  watch.m_retry = now + Milliseconds(250);
  watch.m_load->store(Watch::Load::Loading);
  try {
    endpoint->send(
        call, now + m_limits.m_timeout, [] {},
        [load = watch.m_load, space = call.m_space](wire::SessionResult result) {
          const auto& state = result.mining();
          const bool installed = result.status() == wire::SESSION_READY &&
              state.ok() == 1 && state.space_id() == space && state.life_id();
          load->store(installed ? Watch::Load::Installed : Watch::Load::Pending);
        });
  } catch (const std::exception&) {
    watch.m_load->store(Watch::Load::Pending);
  }
}

void GatewayAdmission::updatePresence() {
  for (auto it = m_watches.begin(); it != m_watches.end();) {
    auto& watch = it->second;
    auto& call = watch.m_call;
    auto peer = watch.m_peer.lock();
    const auto now = UnixMilliseconds();
    if (watch.m_leaving) {
      call.m_event = Presence::Leave;
    } else if (call.m_deadline && now >= call.m_deadline) {
      call.m_event = Presence::Expire;
    } else if (!peer && !watch.m_held) {
      // 首次失联只设一次。重连尚未完成时再断，不重新授予 600 秒。
      if (!call.m_deadline) call.m_deadline = now + 600000;
      call.m_event = Presence::Lost;
    } else if (watch.m_recovering && peer) {
      std::lock_guard lock(peer->m_mutex);
      if (!peer->m_avatar || !peer->m_avatar->m_observer->controlReady()) {
        ++it;
        continue;
      }
      call.m_event = Presence::Resume;
    } else {
      if (peer && !watch.m_held) loadActor(watch, peer);
      ++it;
      continue;
    }
    wire::SessionResult result;
    m_service->presence(call, result);
    if (result.status() != wire::SESSION_READY) {
      ++it;
      continue;
    }
    if (call.m_event == Presence::Expire || call.m_event == Presence::Leave) {
      if (peer) {
        std::lock_guard lock(peer->m_mutex);
        peer->m_revoked = true;
        peer->m_avatar.reset();
      }
      m_owners.erase(it->first);
      it = m_watches.erase(it);
      continue;
    }
    watch.m_recovering = false;
    watch.m_held = call.m_event == Presence::Lost;
    call.m_deadline = result.deadline_unix_ms();
    ++it;
  }
}

void GatewayAdmission::collect(TimePoint now) {
  std::erase_if(m_owners,
                [](const auto& entry) { return entry.second.expired(); });
  std::erase_if(m_links, [&](const auto& entry) {
    return entry.second.m_link.use_count() == 1 &&
           now - entry.second.m_lastUse >= m_limits.m_timeout;
  });
}

}  // namespace pop
