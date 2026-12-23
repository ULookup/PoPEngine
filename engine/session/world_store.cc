// Platform 执行固定业务过程。Worker 只从后台线程发送场景证据和原单号，
// 所有持久结果未知的操作都保留原身份，禁止在 RPC 层重新分配请求号。
#include "engine/session/world_store.h"

#include <grpcpp/grpcpp.h>
#include <yaml-cpp/yaml.h>

#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "engine/session/platform_rpc.h"
#include "godogs/inventory_reader.h"
#include "services/assets/repository.h"
#include "services/assets/settlement.h"
#include "storage/session_mysql.h"
#include "storage/world_query.h"

namespace pop {
namespace {

using std::to_string;

// Worker 通过受信绑定发起的写操作仍由原存储过程复核所有权。
bool HasBinding(const session::CharacterPresence& call) {
  const auto& entry = call.entry();
  const auto& route = call.binding();
  return entry.account() && entry.character() && entry.space() &&
         route.entity() == entry.character() && !route.instance().empty() &&
         route.session_epoch() && route.epoch();
}

// 查单和后台维护共用正常绑定。实时技能不得走普通交易事务。
bool HasIntent(const session::CharacterPresence& call) {
  const auto& intent = call.mining();
  return HasBinding(call) && intent.request_id() &&
         call.entry().request() == intent.request_id() && intent.op() >= 0 &&
         intent.op() != 12 && !IsSkillOp(intent.op());
}

// 按原交易过程传递四种物资的数量。只传现场已核实的交互资格和位置。
void SubmitTrade(const session::TradeCommand& request, wire::MiningReply& out) {
  const auto& call = request.call();
  const auto& entry = call.entry();
  const auto& route = call.binding();
  const auto& intent = call.mining();
  std::string amounts = "[";
  for (int n = 0; n < 4; ++n) {
    if (n) amounts += ",";
    amounts += to_string(n < intent.amounts_size() ? intent.amounts(n) : 0);
  }
  amounts += "]";
  // 只有已显式进入写路径的零号刷新才需要 -1 初始化或推进到期业务。
  const auto row = AssetScalar(
      AssetDomain::Player,
      "CALL pop_world.godogs_trade(?,?,?,?,?,?,?,?,?,?,?,?,?,?,"
      "?,?,?,?,?,?,?,?,?,?,?)",
      {to_string(entry.account()),
       to_string(entry.character()),
       to_string(route.session_epoch()),
       to_string(entry.space()),
       route.instance(),
       to_string(route.epoch()),
       to_string(entry.request()),
       to_string(intent.op() ? intent.op() : -1),
       to_string(intent.qty()),
       to_string(intent.price_version()),
       request.eligible() ? "1" : "0",
       to_string(intent.tool_id()),
       to_string(intent.slot()),
       amounts,
       to_string(intent.site_id()),
       to_string(intent.box_id()),
       to_string(intent.box_version()),
       to_string(intent.kind()),
       to_string(intent.ask_price()),
       to_string(intent.target_cargo()),
       to_string(intent.target_owner()),
       to_string(intent.target_version()),
       to_string(intent.placement_id()),
       request.reason(),
       request.scene_facts().empty() ? "{}" : request.scene_facts()});
  ReadInventory(YAML::Load(row), out);
}

// 生命摘要可含 NUL，进入 ASCII 存储参数前按原有格式编码。
std::string EncodeOfflineState(std::string_view bytes) {
  if (bytes.size() > 128)
    throw std::invalid_argument("offline state exceeds storage capacity");
  constexpr char HEX[] = "0123456789ABCDEF";
  std::string encoded;
  encoded.reserve(bytes.size() * 2);
  for (unsigned char byte : bytes) {
    encoded.push_back(HEX[byte >> 4]);
    encoded.push_back(HEX[byte & 15]);
  }
  return encoded;
}

// 位置、姿态、生命摘要和会话终态仍在同一事务内处理。
void SavePresence(const session::PresenceCommand& request,
                  session::PresenceState& out) {
  const auto& call = request.call();
  const auto& entry = call.entry();
  const auto& route = call.binding();
  auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
  const auto row = YAML::Load(ExecuteWorldScalar(
      *db, "CALL pop_world.godogs_presence(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
      {to_string(call.event()), to_string(entry.account()),
       to_string(entry.character()), to_string(entry.space()),
       to_string(entry.request()), to_string(route.session_epoch()),
       request.instance(), to_string(route.epoch()),
       to_string(call.deadline_unix_ms()), to_string(request.x()),
       to_string(request.y()), to_string(request.z()), to_string(request.yaw()),
       to_string(request.pitch()), to_string(request.stance() & 4),
       EncodeOfflineState(request.offline_state())}));
  out.set_ok(row["ok"].as<int>() != 0);
  if (!out.ok()) return;
  out.set_epoch(row["epoch"].as<Id>());
  out.set_left(row["left"].as<int>() != 0);
  out.set_control(row["control"].as<unsigned>());
  out.set_space(row["space"].as<Id>());
  out.set_deadline(row["deadline"].as<std::int64_t>());
  out.set_x(row["x"].as<float>());
  out.set_y(row["y"].as<float>());
  out.set_z(row["z"].as<float>());
}

// 同一冻结时刻的载荷和乘员按原座位顺序传递，空座不得省略。
session::TruckDecision::State SubmitTruck(
    const session::TruckCommand& request) {
  const auto& entry = request.call().entry();
  const auto& route = request.call().binding();
  const auto& car = request.car();
  std::string members = "[";
  for (const auto passenger : car.occupants()) {
    if (members.size() > 1) members += ",";
    members += to_string(passenger);
  }
  members += "]";
  auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
  const auto decision = ExecuteWorldScalar(
      *db, "CALL pop_world.godogs_truck(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
      {to_string(entry.request()), to_string(entry.space()),
       to_string(car.destination()), route.instance(), to_string(route.epoch()),
       to_string(request.destination_epoch()), to_string(car.vehicle_id()),
       to_string(car.cargo_id()), to_string(car.control_version()), members,
       to_string(car.x()), to_string(car.y()), to_string(car.z()),
       to_string(car.cargo_version()), to_string(car.cargo_half())});
  if (decision == "1") return session::TruckDecision::COMMITTED;
  if (decision == "0") return session::TruckDecision::REJECTED;
  return session::TruckDecision::UNKNOWN;
}

// 只导出场景邮箱需要的结果。以前入场的已提交效果不再修改本次生命。
void CopyEffect(const SettlementResult& row, session::EconomyRecord* out) {
  out->set_operation(row.m_operation);
  out->set_character(row.m_character);
  out->set_generation(row.m_generation);
  out->set_item(row.m_item);
  out->set_quantity(row.m_quantity);
  out->set_sequence(row.m_sequence);
  out->set_health(row.m_health);
  out->set_apply(row.m_state == "APPLY_COMMITTED" && !row.m_priorVisit);
}

// 生命周期和道具效果分别按原业务身份提交。读取失败不抹去已取得的确认。
void SyncWorld(const session::EconomySync& request, session::EconomyPage& out) {
  const WorldAuthority authority{.m_space = request.space(),
                                 .m_ownerEpoch = request.owner_epoch(),
                                 .m_instance = request.instance()};
  if (request.has_life()) {
    const auto& life = request.life();
    const auto result =
        life.life_id().empty()
            ? RegisterAssetLife(authority, life.entity(), life.generation())
            : CommitAssetDeath(authority, life.life_id(), life.entity(),
                               life.generation(), life.recipient(), life.item(),
                               life.quantity());
    if (result.m_code == AssetCode::Committed) {
      out.set_life_id(result.m_lifeId.empty() ? result.m_operation
                                              : result.m_lifeId);
      out.set_dead(result.m_state == "DEAD");
    }
  }
  if (request.has_proposal()) {
    const auto& proposal = request.proposal();
    const auto result = DecideAssetEffect(authority, proposal.operation(),
                                          proposal.apply(), proposal.health());
    out.set_effect_committed(result.m_code == AssetCode::Committed);
  }
  if (!request.read_page()) return;
  try {
    auto rows = ReadAssetDecisions(authority, request.after_sequence());
    for (const auto& row : rows) CopyEffect(row, out.add_decisions());
    if (rows.empty()) {
      auto pending = PendingAssetEffects(authority);
      if (!pending.empty()) CopyEffect(pending.front(), out.mutable_pending());
    }
    out.set_page_ready(true);
  } catch (const std::exception&) {
    // 保留已完成的两类写入回执。Worker 下轮仍按原恢复游标读取。
    out.set_page_ready(false);
  }
}

// RPC 层只报告业务可用性。数据库异常可能发生在提交之后，不能当作明确拒绝。
template <typename Work>
grpc::Status RunStore(grpc::ServerContext* context, Work work) {
  if (context->IsCancelled()) return grpc::Status::CANCELLED;
  try {
    work();
    return grpc::Status::OK;
  } catch (const std::exception&) {
    return {grpc::StatusCode::UNAVAILABLE, "world operation result unknown"};
  }
}

// 只在 Platform 的内部业务端口装配。RPC 不接受可执行语句或存储过程名。
class WorldStoreService final : public session::WorldStore::Service {
 public:
  // 市场、背包、护送及首次初始化沿用原单和跨角色事务。
  grpc::Status Trade(grpc::ServerContext* context,
                     const session::TradeCommand* request,
                     wire::MiningReply* out) override {
    if (!HasIntent(request->call()))
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid trade binding"};
    return RunStore(context, [&] { SubmitTrade(*request, *out); });
  }

  // 使用原有独立读取池，避免慢交易占用本人的只读视图连接。
  grpc::Status PlayerView(grpc::ServerContext* context,
                          const session::CharacterPresence* call,
                          wire::MiningReply* out) override {
    if (!HasIntent(*call) || call->mining().op() ||
        !call->binding().generation())
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid view binding"};
    return RunStore(context, [&] {
      const auto& entry = call->entry();
      const auto& route = call->binding();
      const auto row =
          AssetScalar(AssetDomain::PlayerView,
                      "CALL pop_world.godogs_player_view(?,?,?,?,?,?,?)",
                      {to_string(entry.account()), to_string(entry.character()),
                       to_string(route.session_epoch()),
                       to_string(entry.space()), route.instance(),
                       to_string(route.epoch()), to_string(entry.request())});
      ReadInventory(YAML::Load(row), *out);
    });
  }

  // 未绑定时只允许查询本人的会话，不允许改变控制权。
  grpc::Status RecordPresence(grpc::ServerContext* context,
                              const session::PresenceCommand* request,
                              session::PresenceState* out) override {
    const auto& call = request->call();
    if (!call.entry().account() || !call.entry().character() ||
        !call.entry().space() || request->instance().empty() ||
        call.event() > unsigned(Presence::Leave) ||
        (call.event() != unsigned(Presence::Query) &&
         (!HasBinding(call) ||
          call.binding().instance() != request->instance())))
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid presence binding"};
    return RunStore(context, [&] { SavePresence(*request, *out); });
  }

  // 已离场的会话可按原身份重试，合同是否已支付仍由原过程判断。
  grpc::Status EscortLeave(grpc::ServerContext* context,
                           const session::CharacterPresence* call,
                           session::EscortResult* out) override {
    const auto expired = call->event() == unsigned(Presence::Expire);
    if (!HasBinding(*call) ||
        (!expired && call->event() != unsigned(Presence::Leave)))
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid escort binding"};
    return RunStore(context, [&] {
      auto db = OpenSessionMysql("POP_PLAYER_MYSQL_");
      const auto result =
          ExecuteWorldScalar(*db, "CALL pop_world.godogs_m5_leave(?,?,?,?,?)",
                             {to_string(call->entry().character()),
                              to_string(call->binding().session_epoch()),
                              to_string(call->entry().space()),
                              call->binding().instance(), expired ? "1" : "0"});
      out->set_committed(result == "1");
    });
  }

  // 交接拒绝、确认和未知三种结果分别返回给已冻结的场景。
  grpc::Status Truck(grpc::ServerContext* context,
                     const session::TruckCommand* request,
                     session::TruckDecision* out) override {
    if (!HasBinding(request->call()) ||
        request->call().event() != unsigned(Presence::Transfer) ||
        request->car().transfer_state() != 1)
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid truck binding"};
    return RunStore(context, [&] { out->set_state(SubmitTruck(*request)); });
  }

  // 复用通用经济模块的持久身份、提交顺序和场景归属校验。
  grpc::Status SyncEconomy(grpc::ServerContext* context,
                           const session::EconomySync* request,
                           session::EconomyPage* out) override {
    if (!request->space() || !request->owner_epoch() ||
        request->instance().empty())
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid world authority"};
    return RunStore(context, [&] { SyncWorld(*request, *out); });
  }
};

}  // namespace

std::unique_ptr<grpc::Service> MakeWorldStore() {
  return std::make_unique<WorldStoreService>();
}

wire::MiningReply PlatformTrade(const session::CharacterPresence& call,
                                const wire::MiningReply& eligibility) {
  session::TradeCommand request;
  *request.mutable_call() = call;
  request.set_eligible(eligibility.ok() == 1);
  request.set_reason(eligibility.reason());
  request.set_scene_facts(eligibility.scene_facts());
  auto stub = session::WorldStore::NewStub(PlatformChannel());
  return AwaitPlatform<wire::MiningReply>(
      [&](grpc::ClientContext* ctx, grpc::CompletionQueue* cq) {
        return stub->AsyncTrade(ctx, request, cq);
      });
}

wire::MiningReply PlatformPlayerView(const session::CharacterPresence& call) {
  auto stub = session::WorldStore::NewStub(PlatformChannel());
  return AwaitPlatform<wire::MiningReply>(
      [&](grpc::ClientContext* ctx, grpc::CompletionQueue* cq) {
        return stub->AsyncPlayerView(ctx, call, cq);
      });
}

session::PresenceState PlatformPresence(const session::CharacterPresence& call,
                                        const std::string& instance,
                                        Presence op, Position position,
                                        const FootState& stance,
                                        std::string_view offline) {
  session::PresenceCommand request;
  *request.mutable_call() = call;
  request.mutable_call()->set_event(unsigned(op));
  request.set_instance(instance);
  request.set_x(position.m_x);
  request.set_y(position.m_y);
  request.set_z(position.m_z);
  request.set_yaw(stance.m_yaw);
  request.set_pitch(stance.m_pitch);
  request.set_stance(stance.m_flags & 4);
  if (!offline.empty())
    request.set_offline_state(offline.data(), offline.size());
  auto stub = session::WorldStore::NewStub(PlatformChannel());
  return AwaitPlatform<session::PresenceState>(
      [&](grpc::ClientContext* ctx, grpc::CompletionQueue* cq) {
        return stub->AsyncRecordPresence(ctx, request, cq);
      });
}

bool PlatformEscortLeave(const session::CharacterPresence& call) {
  auto stub = session::WorldStore::NewStub(PlatformChannel());
  const auto reply = AwaitPlatform<session::EscortResult>(
      [&](grpc::ClientContext* ctx, grpc::CompletionQueue* cq) {
        return stub->AsyncEscortLeave(ctx, call, cq);
      });
  return reply.committed();
}

int PlatformTruck(const session::CharacterPresence& call,
                  const wire::VehiclePose& car, Id destination_epoch) {
  session::TruckCommand request;
  *request.mutable_call() = call;
  *request.mutable_car() = car;
  request.set_destination_epoch(destination_epoch);
  auto stub = session::WorldStore::NewStub(PlatformChannel());
  const auto reply = AwaitPlatform<session::TruckDecision>(
      [&](grpc::ClientContext* ctx, grpc::CompletionQueue* cq) {
        return stub->AsyncTruck(ctx, request, cq);
      });
  if (reply.state() == session::TruckDecision::COMMITTED) return 1;
  if (reply.state() == session::TruckDecision::REJECTED) return 0;
  return -1;
}

session::EconomyPage PlatformSyncEconomy(const session::EconomySync& request) {
  auto stub = session::WorldStore::NewStub(PlatformChannel());
  return AwaitPlatform<session::EconomyPage>(
      [&](grpc::ClientContext* ctx, grpc::CompletionQueue* cq) {
        return stub->AsyncSyncEconomy(ctx, request, cq);
      });
}

}  // namespace pop
