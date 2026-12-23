// 区域节点只接收主场景授权的一步帧，不提供玩家登录、写库或独立经济决定。
#include "engine/session/region_rpc.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

#include "engine/core/log.h"
#include "engine/net/business_queue.h"
#include "engine/net/grpc_tls.h"
#include "engine/scene/region_port.h"
#include "engine/session/platform_rpc.h"
#include "engine/spatial/spatial_map.h"
#include "godogs/region_simulation.h"
#include "region.grpc.pb.h"

namespace pop {
namespace {

constexpr std::size_t MAX_REGION_BYTES = 2 * 1024 * 1024;
constexpr std::size_t MAX_CACHED_REGIONS = 16;
// 同一台机器上的两个独立区域也可以同时执行，总排队上限保持不变。
constexpr unsigned REGION_LANES = 2;

// 状态只用于延续物理求解器。未采用的结果不改变场景，后续从已提交镜像重建。
class Simulations {
 public:
  // 所有区域使用本机相同版本的道路资源。
  explicit Simulations(std::string instance) : m_instance(std::move(instance)) {
    const auto* road = std::getenv("GODOGS_ROAD_MAP");
    if (!road || !*road) throw std::invalid_argument("region needs road map");
    m_road = road;
  }

  // 单台节点的可复用求解器具有硬上限，冷区域允许从快照重新加载。
  void advance(const region::Batch& input, region::Result& output) {
    const auto& key = input.key();
    if (!key.space() || !key.epoch() || !key.tick() || !key.region() ||
        key.region() > 256 || !key.revision() || key.origin().size() != 36 ||
        key.resource() != 2 || key.physics() != input.has_truck() ||
        input.walkers_size() > 8192 || input.blockers_size() > 16384)
      throw std::invalid_argument("invalid region work");
    std::shared_ptr<Item> item;
    {
      std::lock_guard lock(m_mutex);
      // 徒步和各独立车身分开借用求解器，仍共享原有的缓存数量上限。
      Id vehicle = key.physics() ? input.truck().pose().vehicle_id() : 0;
      if (key.physics() && !vehicle)
        throw std::invalid_argument("missing truck");
      auto slot =
          std::make_tuple(key.origin(), key.space(), key.region(), vehicle);
      if (!m_cache.contains(slot) && m_cache.size() >= MAX_CACHED_REGIONS) {
        auto oldest = m_cache.end();
        for (auto it = m_cache.begin(); it != m_cache.end(); ++it) {
          if (it->second.use_count() != 1) continue;
          if (oldest == m_cache.end() ||
              it->second->m_used < oldest->second->m_used)
            oldest = it;
        }
        if (oldest == m_cache.end())
          throw std::runtime_error("region cache busy");
        m_cache.erase(oldest);
      }
      auto& current = m_cache[slot];
      if (!current) current = std::make_shared<Item>();
      item = current;
      item->m_used = ++m_serial;
    }
    // 缓存锁不跨越地形读取、碰撞检测和 Jolt 求解。
    std::lock_guard guard(item->m_mutex);
    if (!item->m_simulation)
      item->m_simulation = std::make_unique<haul::RegionSimulation>(
          m_road.c_str(), key.resource());
    item->m_simulation->run(input, output);
    output.set_worker(m_instance);
  }

 private:
  struct Item {
    std::mutex m_mutex;  // 同一辆车在本机只推进一个物理步。
    Id m_used = 0;       // 本进程最近一次使用顺序。
    std::unique_ptr<haul::RegionSimulation> m_simulation;  // 区域道路及车身。
  };
  std::string m_instance;  // 真实执行进程 UUID。
  std::string m_road;      // 地形配置。
  std::mutex m_mutex;      // 仅保护区域目录及访问顺序。
  Id m_serial = 0;         // 仅用于回收缓存。
  std::map<std::tuple<std::string, SpaceId, Id, Id>, std::shared_ptr<Item>>
      m_cache;  // 物理缓存。
};

// 区域专用 GameWorker 仅监听内部双向认证接口。
class Peer final : public NetworkListener, public region::Simulation::Service {
 public:
  // 先装配地图，在允许建车之前完成 Jolt 初始化。
  Peer(const RegionConfig& settings, const std::string& instance)
      : m_map(SpatialMap::Load(settings.m_mapFile)), m_compute(instance) {
    if (m_map->version() != 2)
      throw std::invalid_argument("invalid region map");
    const auto& local = *settings.m_listen;
    grpc::ServerBuilder builder;
    grpc::ResourceQuota quota;
    quota.SetMaxThreads(8);
    builder.SetResourceQuota(quota);
    builder.SetMaxReceiveMessageSize(MAX_REGION_BYTES);
    builder.AddChannelArgument(GRPC_ARG_MAX_CONCURRENT_STREAMS, 32);
    builder.AddListeningPort(SessionAddress(local.m_endpoint),
                             ControlCredentials(local.m_tls));
    builder.RegisterService(this);
    m_grpc = builder.BuildAndStart();
    if (!m_grpc) throw std::runtime_error("cannot listen for region steps");
  }

  // 停止接收控制帧之后才释放物理资源。
  ~Peer() override {
    m_grpc->Shutdown(std::chrono::system_clock::now());
    m_grpc->Wait();
  }

  // 只回送同一批次的模拟结果，不触发任何写库、发奖或回包。
  grpc::Status Advance(grpc::ServerContext* context, const region::Batch* input,
                       region::Result* output) override {
    if (context->IsCancelled()) return grpc::Status::CANCELLED;
    try {
      m_compute.advance(*input, *output);
      return grpc::Status::OK;
    } catch (const std::exception&) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "region simulation rejected"};
    }
  }

 private:
  std::shared_ptr<const SpatialMap> m_map;  // 地图资源长于物理对象。
  Simulations m_compute;                    // 进程内区域集合。
  std::unique_ptr<grpc::Server> m_grpc;     // 只监听区域计算。
};

// 所有本地、远端执行都从独立队列投递，场景线程只检查 future 的就绪标记。
class Dispatcher final : public NetworkListener, public RegionPort {
 public:
  // 0 为本机，1 到 N 为配置中对应的执行节点。
  Dispatcher(const Config& config, std::string instance)
      : m_settings(*config.m_regions),
        m_instance(std::move(instance)),
        m_local(m_instance),
        m_control(region::Placement::NewStub(
            SessionChannel(*config.m_sessions->m_control, true))),
        m_planner(
            NetLimits{.m_queueEntries = 16, .m_timeout = Milliseconds(250)}) {
    const NetLimits quota{.m_queueEntries = 32 / REGION_LANES,
                          .m_queueBytes = 8 * MAX_REGION_BYTES / REGION_LANES,
                          .m_timeout = Milliseconds(20)};
    m_queues.emplace_back(std::make_unique<Destination>(quota));
    for (const auto& peer : m_settings.m_peers) {
      auto channel = SessionChannel(peer, true);
      if (!channel->WaitForConnected(std::chrono::system_clock::now() +
                                     std::chrono::seconds(2)))
        throw std::runtime_error("region peer unavailable during startup");
      m_peers.push_back(region::Simulation::NewStub(channel));
      m_queues.emplace_back(std::make_unique<Destination>(quota));
    }
    if (auto* trace = std::getenv("GODOGS_REGION_TRACE")) {
      m_events.open(trace);
      if (!m_events) throw std::runtime_error("cannot open region trace");
      m_events << "space\tepoch\ttick\tregion\trevision\tphase\tentity\tx\tz\ts"
                  "eq\tcargo\tseats\torigin\tworker\n";
      m_writer = std::make_unique<BusinessQueue>(
          NetLimits{.m_queueEntries = 4096, .m_queueBytes = 2097152});
    }
    g_regions = this;
    LOG_INFO("event=regions_ready regions={} peers={}",
             m_settings.m_owners.size(), m_peers.size());
  }

  // 由主线程在场景执行器退出后回收。
  ~Dispatcher() override {
    g_regions = nullptr;
    m_queues.clear();
    m_writer.reset();
  }

  const RegionConfig& config() const override { return m_settings; }
  const std::string& origin() const override { return m_instance; }

  std::future<region::Result> send(unsigned destination, region::Batch request,
                                   TimePoint deadline) override {
    auto done = std::make_shared<std::promise<region::Result>>();
    auto reply = done->get_future();
    const auto bytes = request.SpaceUsedLong();
    if (destination >= m_queues.size() ||
        request.ByteSizeLong() > MAX_REGION_BYTES ||
        !m_queues[destination]->next().submit(
            bytes, [this, done, destination, deadline,
                    request = std::move(request)](bool start) {
              region::Result result;
              try {
                const auto left = deadline - Clock::now();
                if (start && left > Clock::duration::zero()) {
                  if (!destination) {
                    m_local.advance(request, result);
                  } else {
                    grpc::ClientContext ctx;
                    ctx.set_deadline(std::chrono::system_clock::now() + left);
                    const auto status = m_peers[destination - 1]->Advance(
                        &ctx, request, &result);
                    if (!status.ok()) result.Clear();
                  }
                }
              } catch (const std::exception&) {
                result.Clear();
              }
              if (Clock::now() > deadline) result.Clear();
              done->set_value(std::move(result));
            }))
      done->set_value({});
    return reply;
  }

  std::future<region::Layout> balance(region::Load request) override {
    auto done = std::make_shared<std::promise<region::Layout>>();
    auto reply = done->get_future();
    const auto bytes = request.SpaceUsedLong();
    if (!m_planner.submit(
            bytes, [this, done, request = std::move(request)](bool start) {
              region::Layout next;
              if (start) {
                grpc::ClientContext ctx;
                ctx.set_deadline(std::chrono::system_clock::now() +
                                 Milliseconds(250));
                if (!m_control->Balance(&ctx, request, &next).ok())
                  next.Clear();
              }
              done->set_value(std::move(next));
            }))
      done->set_value({});
    return reply;
  }

  bool tracing() const override { return bool(m_writer); }
  void trace(RegionTrace e) override {
    if (!m_writer) return;
    m_writer->submit(sizeof(e) + 256, [this, e = std::move(e)](bool) {
      const auto& k = e.m_key;
      m_events << k.space() << '\t' << k.epoch() << '\t' << k.tick() << '\t'
               << k.region() << '\t' << k.revision() << '\t'
               << (k.physics() ? "truck" : "foot") << '\t' << e.m_entity << '\t'
               << e.m_x << '\t' << e.m_z << '\t' << e.m_seq << '\t' << e.m_cargo
               << '\t' << e.m_seats << '\t' << k.origin() << '\t' << e.m_worker
               << '\n';
      if (k.tick() % 20 == 0) m_events.flush();
    });
  }

 private:
  // 每个目的节点独享自己的请求预算，异常节点不会占用其他节点的发送线程。
  struct Destination {
    explicit Destination(NetLimits quota) {
      for (auto& lane : m_lanes) lane = std::make_unique<BusinessQueue>(quota);
    }
    BusinessQueue& next() {
      return *m_lanes[m_next.fetch_add(1, std::memory_order_relaxed) %
                      REGION_LANES];
    }
    std::array<std::unique_ptr<BusinessQueue>, REGION_LANES>
        m_lanes;                      // 独立的请求队列。
    std::atomic<unsigned> m_next{0};  // 各场景共享轮转位置。
  };
  const RegionConfig m_settings;  // 分界和初始放置。
  const std::string m_instance;   // 主场景身份。
  Simulations m_local;            // 本机承担的区域。
  std::vector<std::unique_ptr<region::Simulation::Stub>>
      m_peers;                                         // 相应区域通道。
  std::unique_ptr<region::Placement::Stub> m_control;  // 非实时分配建议。
  std::ofstream m_events;                   // 仅在显式演练环境记录结果来源。
  std::unique_ptr<BusinessQueue> m_writer;  // 追踪独立于游戏队列。
  BusinessQueue m_planner;                  // 控制面不占用区域队列。
  std::vector<std::unique_ptr<Destination>> m_queues;  // 本机及远端的投递资源。
};
}  // namespace

std::unique_ptr<NetworkListener> StartRegions(const Config& config,
                                              const std::string& instance) {
  if (config.m_regions->m_listen)
    return std::make_unique<Peer>(*config.m_regions, instance);
  return std::make_unique<Dispatcher>(config, instance);
}
}  // namespace pop
