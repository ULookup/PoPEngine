// 隔离联调装配正式的 GameWorker 日志和 Platform 事务。由配套脚本创建
// 独立数据库、凭据和本地端口。只输入已裁定事实，不代替攻击几何与时序测试。
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

#include "combat_batch.pb.h"
#include "engine/session/platform_rpc.h"
#include "godogs/combat_delivery.h"
#include "session_rpc.pb.h"

namespace pop {
namespace {

// 失败只说明对应参与者和处理阶段，不暴露连接参数。
void Check(bool ok, const char* why) {
  if (!ok) throw std::runtime_error(why);
}

// 两个互杀成员直接读取 godogs_timeline 的决定。503 是不依赖本组的独立射空。
void ReadDuel(Id who, const char* suffix, google::protobuf::MessageLite& value) {
  const char* dir = std::getenv("GODOGS_DUEL_DIR");
  Check(dir && *dir, "缺少本次场景同刻决定目录");
  std::ifstream in(std::filesystem::path(dir) / (std::to_string(who) + suffix), std::ios::binary);
  Check(in && value.ParseFromIstream(&in), "本轮时序用例须先导出同刻意图和决定");
}

wire::MiningRequest Shot(Id who) {
  wire::MiningRequest request;
  if (who != 503) {
    ReadDuel(who, ".intent", request);
    return request;
  }
  request.set_request_id(2406764076497600001ULL + who * 2);
  request.set_op(42);
  request.set_tool_id(8000 + who);
  request.set_slot(1);
  request.set_life_id(1);
  request.set_hit_x(-1.f);
  request.set_intent_kind(1);
  request.set_intent_seq(7);
  request.set_movement_seq(45);
  return request;
}

// 正式发布入口处理同一时刻的三条关键事实。收件故障由脚本在独立库设置。
void Publish() {
  CombatGroup group;
  for (const Id who : {501, 503, 502}) {
    const auto request = Shot(who);
    wire::MiningReply reply;
    if (who != 503) {
      ReadDuel(who, ".result", reply);
      Check(reply.request_id() == request.request_id() && reply.victim_id() == 1003 - who &&
                reply.damage() == 10 && !reply.victim_hp(), "场景互杀原单不一致");
      std::cout << "交付原单\t" << who << "\t" << request.request_id()
                << "\t命中 " << reply.victim_id() << "\t伤害 " << reply.damage() << '\n';
    } else {
      reply.set_space_id(101);
      reply.set_request_id(request.request_id());
      reply.set_receipt_id(request.request_id());
      reply.set_receipt_op(42);
      reply.set_op(42);
      reply.set_ok(1);
      reply.set_reason("未接触到有效目标");
      reply.set_scene_facts(R"({"world":1,"instant":1777712345678,"life":1,"loaded_before":1,"practice":[],"actors":[],"hunt":[],"hits":[]})");
    }
    CombatSlot slot;
    Check(slot.healthy(), "无法预留射击记录");
    slot.publish(101, 2, 1000 + who, who, 1, request, reply, &group);
  }
  group.commit();
  wire::MiningReply receipt;
  Check(QueryCombat(502, Shot(502).request_id(), receipt) &&
            receipt.scene_facts().starts_with("wal:"),
        "第二名出手者未取得现场原单");
}

// 检查真实落盘文件。独立记录不与互杀共用一笔收件。
void Inspect(const std::filesystem::path& file) {
  journal::Batch batch;
  std::ifstream source(file, std::ios::binary);
  Check(batch.ParseFromIstream(&source) && batch.rows_size() == 2 &&
            batch.rows(0).character() == 501 &&
            batch.rows(0).peers_size() == 1 &&
            batch.rows(0).peers(0).character() == 502 &&
            batch.rows(1).character() == 503 &&
            !batch.rows(1).peers_size(),
        "实际日志未按同刻关联关系分组");
  std::cout << "WAL 501、502 共用一个决定，503 单独提交\n";
}

// 启动时已从本地 WAL 或 Platform 收件表恢复索引，再经正式回调查旧号。
wire::MiningReply ColdOrder(Id who, const wire::MiningRequest& request) {
  wire::MiningReply receipt;
  Check(RecallCombat(who, request, receipt) &&
            receipt.scene_facts() == "history",
        "恢复后未识别成员原号");
  session::CharacterPresence call;
  call.mutable_entry()->set_space(101);
  call.mutable_entry()->set_character(who);
  call.mutable_entry()->set_request(request.request_id());
  *call.mutable_mining() = request;
  std::promise<wire::SessionResult> result;
  auto answer = result.get_future();
  FinishCombat(call, std::move(receipt),
               [&](auto reply) { result.set_value(std::move(reply)); },
               Clock::now() + std::chrono::seconds(4));
  const auto reply = answer.get();
  Check(reply.status() == wire::SESSION_READY && reply.has_mining(),
        "成员冷查询未得到明确结论");
  return reply.mining();
}

// 原号重发只能取得本人的原始结果。方向变化也必须拒绝重做。
void Recover() {
  Check(DrainCombat(Clock::now() + std::chrono::seconds(8),
                    {.m_space = 101}),
        "等待相关组资产事务超时");
  for (const Id who : {501, 502, 503}) {
    auto request = Shot(who);
    const auto reply = ColdOrder(who, request);
    Check(reply.request_id() == request.request_id() && reply.ok() == 1 &&
              reply.op() == 42 &&
              reply.victim_id() == (who == 503 ? 0 : 1003 - who) &&
              reply.damage() == (who == 503 ? 0 : 10) &&
              !reply.victim_hp() && !reply.bag_max_slots(),
          "原单恢复结果与本人的射击决定不符");
    request.set_hit_x(-request.hit_x());
    request.set_hit_y(-request.hit_y());
    Check(!ColdOrder(who, request).ok(), "原号换方向未被拒绝");
    std::cout << "冷查 " << who << " 原单 " << reply.request_id()
              << " 命中 " << reply.victim_id() << " 伤害 " << reply.damage()
              << "，同号换方向已拒绝\n";
  }
}

// 首段没有可靠原单，只有第二段致死。两次查询必须严格区分证据范围。
wire::MiningRequest Slash(bool follow) {
  wire::MiningRequest request;
  request.set_request_id(follow ? 9954 : 9955);
  if (follow) request.set_contract_id(9955);
  request.set_op(50);
  request.set_tool_id(9503);
  request.set_slot(1);
  request.set_life_id(1);
  request.set_hit_y(1.f);
  request.set_intent_kind(1);
  request.set_intent_seq(8);
  return request;
}

// 精英与接单人同步阵亡。场景已确认参加资格，平台只核对原生命和合同。
void Elite() {
  CombatGroup group;
  CombatSlot player;
  CombatSlot world;
  Check(player.healthy() && world.healthy(), "没有精英结算预留");
  wire::MiningReply reply;
  reply.set_ok(1);
  reply.set_space_id(101);
  reply.set_request_id(9954);
  reply.set_receipt_id(9954);
  reply.set_receipt_op(50);
  reply.set_op(50);
  reply.set_scene_facts(
      R"({"world":1,"instant":1777712350000,"life":1,"skill_root":9955,)"
      R"("practice":[],"actors":[],"hunt":[],"hits":[{"victim":900001013,)"
      R"("vlife":1,"kind":3,"damage":18,"hp":0,"actual_hp":0,"result":1,)"
      R"("vx":40,"vz":112}],"bounty":{"id":1,"hunter":503,"actor_life":1,)"
      R"("life":1,"stage":4,"next_ms":1777712380000,"note":"精英已击败"}})");
  player.publish(101, 2, 1503, 503, 1, Slash(true), reply, &group);
  wire::MiningRequest beast;
  beast.set_op(-2);
  beast.set_request_id(177771235000099ULL);
  reply.Clear();
  reply.set_ok(1);
  reply.set_space_id(101);
  reply.set_op(-2);
  reply.set_request_id(beast.request_id());
  reply.set_scene_facts(
      R"({"world":1,"instant":1777712350000,"practice":[],)"
      R"("actors":[{"id":503,"x":40,"z":112}],"hunt":[{"id":900001013,)"
      R"("life":1,"victim":503,"vlife":1,"damage":10,"hp":0,"guard":1}]})");
  world.publish(101, 2, 0, 0, 0, beast, reply, &group);
  group.commit();
  Check(DrainCombat(Clock::now() + std::chrono::seconds(8),
                    {.m_space = 101, .m_character = 503, .m_criticalOnly = true}),
        "精英同步阵亡没有完成");
}

// 重启后再次拿到起手原号时，未保存的上挑不能伪造命中，也不能重开整招。
void VerifyRoot() {
  const auto first = ColdOrder(503, Slash(false));
  const auto last = ColdOrder(503, Slash(true));
  Check(!first.ok() && !first.damage() &&
            first.reason().find("上挑证据不足") != std::string::npos &&
            first.reason().find("9954") != std::string::npos &&
            last.ok() == 1 && last.victim_id() == 900001013 &&
            last.damage() == 18 && last.victim_hp() == 0,
        "上挑查询和下压原单混淆");
  std::cout << "起手 9955 禁止重放，" << first.reason()
            << "，下压 9954 原单伤害 " << last.damage() << '\n';
}

// 测试进程内分开装配两个正式端点，仍经本机 mTLS RPC 收件，没有直写接口。
void Exercise(const std::string& phase, const std::string& dir,
              std::uint16_t business, std::uint16_t combat) {
  const TlsFiles tls{.m_ca = dir + "/cert.pem",
                     .m_certificate = dir + "/cert.pem",
                     .m_key = dir + "/key.pem",
                     .m_peerName = "delivery.test"};
  SessionConfig config;
  config.m_persistence = SessionEndpoint{{"127.0.0.1", business}, tls};
  config.m_settlement = SessionEndpoint{{"127.0.0.1", combat}, tls};
  const auto server = ListenPersistence(config, {}, false);
  const auto client = ConnectPlatform(config);
  {
    CombatDelivery delivery("worker-a");
    if (phase == "publish")
      Publish();
    else if (phase == "elite")
      Elite();
    else if (phase == "root")
      VerifyRoot();
    else
      Recover();
  }
  if (phase == "publish") Inspect(dir + "/combat/1.wal");
}
}  // namespace
}  // namespace pop

// 路径与端口由 godogs_combat_inbox.py 的本次临时目录提供。
int main(int argc, char** argv) {
  try {
    if (argc != 5 || !std::getenv("GODOGS_COMBAT_DIR")) return 2;
    pop::Exercise(argv[1], argv[2], std::stoi(argv[3]), std::stoi(argv[4]));
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "战斗交付演练未完成 " << error.what() << '\n';
    return 1;
  }
}
