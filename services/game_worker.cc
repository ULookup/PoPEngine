// 装配 Player 与 Scene 分片，按 Space 路由输入，由计算线程回投任务结果。
// 停机时关闭投递入口、取消积压请求并回收线程。

#include "services/game_worker.h"

#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <exception>
#include <map>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "engine/core/log.h"
#include "engine/runtime/execution_shard.h"
#include "engine/scene/map_simulation.h"
#include "engine/scene/phase_queries.h"
#include "engine/scene/scene_shard.h"
#include "engine/scene/space_management.h"
#include "godogs/combat_delivery.h"
#include "services/admission/player_queue.h"

namespace pop {
namespace {

// 跨 Space 轮流领取后台任务的计算池，工作线程将结果投回来源通道。
class ComputePool : public PhaseQueries {
 public:
  // 借用由 Runtime 持有的通道，工作线程结束前它们必须保持有效。
  explicit ComputePool(std::vector<SpaceChannel*> channels)
      : m_channels(std::move(channels)) {}

  // 创建 threads 个计算线程，等待可领取的快照任务。
  void start(unsigned threads) {
    m_width = std::min(threads, 32u);
    for (unsigned i = 0; i < threads; ++i) {
      m_threads.emplace_back([this](std::stop_token stop) { run(stop); });
    }
  }

  // 分片协助领取当前批次的分段。队列饱和或停机时在调用线程继续计算。
  void run(QueryPhase phase, std::size_t count, const PhaseQuery& query,
           PhaseMetrics& metrics) override {
    const auto parts = std::min<std::size_t>(count, 2 * m_width);
    if (!parts) {
      for (std::size_t i = 0; i < count; ++i) query(i);
      return;
    }
    auto batch = std::make_shared<Batch>(phase, count, parts, query);
    {
      std::lock_guard guard(m_mutex);
      if (!m_stopping) {
        const auto capacity = 2 * m_width - m_stages.size();
        const auto helpers =
            std::min({capacity, parts - 1, std::size_t(m_width)});
        for (std::size_t i = 0; i < helpers; ++i) m_stages.push_back(batch);
        if (helpers) m_available.notify_all();
      }
    }
    batch->compute(false);
    const auto waiting = Clock::now();
    std::unique_lock done(batch->m_mutex);
    if (batch->m_completed != parts) {
      batch->m_finished.wait(done, [&] { return batch->m_completed == parts; });
      metrics.m_waitMicros +=
          std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() -
                                                                waiting)
              .count();
    }
    metrics.m_workerBatches += batch->m_workerParts;
    done.unlock();
    {
      std::lock_guard guard(m_mutex);
      std::erase(m_stages, batch);
    }
    if (batch->m_error) std::rethrow_exception(batch->m_error);
  }

  // 以 now 为任务创建时刻投递到 channel，受理后唤醒一个计算线程。
  Admission submit(SpaceChannel& channel, Work work, TimePoint now) {
    // 入队与唤醒共用扫描队列时的锁，避免线程在检查与休眠之间漏掉通知。
    std::lock_guard lock(m_mutex);

    // status 是当次入队结果；只有成功才需要通知正在等待的线程。
    auto status = channel.m_mailbox.post(
        {work.m_key.m_entity, now, std::move(work), {}}, Clock::now());
    if (status == Admission::Accepted) {
      m_available.notify_one();
    }
    return status;
  }

  // 向所有计算线程请求停止，并等待它们完成退出。
  void stop() {
    {
      std::lock_guard guard(m_mutex);
      m_stopping = true;
      m_stages.clear();
    }
    for (auto& thread : m_threads) {
      thread.request_stop();
    }
    m_threads.clear();
  }

 private:
  // 活动阶段由发起线程共享持有。最后一个分段完成后调用方才可提交或修改快照。
  struct Batch {
    // 绑定不可变的空间、Tick 与资源标识，并借用当前调用栈内的分段函数。
    Batch(QueryPhase phase, std::size_t count, std::size_t parts,
          const PhaseQuery& query)
        : m_phase(phase), m_count(count), m_parts(parts), m_query(query) {}

    // 原子领取互不重叠的区间。即使工作线程仍在做导航，Scene 也能接手剩余分段。
    void compute(bool worker) {
      for (;;) {
        const auto part = m_next.fetch_add(1);
        if (part >= m_parts) return;
        std::exception_ptr error;
        try {
          for (auto i = m_count * part / m_parts;
               i < m_count * (part + 1) / m_parts; ++i)
            m_query(i);
        } catch (...) {
          error = std::current_exception();
        }
        std::lock_guard guard(m_mutex);
        if (error && !m_error) m_error = error;
        m_workerParts += worker;
        if (++m_completed == m_parts) m_finished.notify_one();
      }
    }
    const QueryPhase m_phase;            // 本次输入及输出唯一所属的阶段。
    const std::size_t m_count;           // 该步的独立计算项数。
    const std::size_t m_parts;           // 受 Worker 宽度约束的分段总数。
    const PhaseQuery& m_query;           // 所有分段结束后即失效。
    std::atomic_size_t m_next{0};        // 下一个可领取的分段。
    std::mutex m_mutex;                  // 保护阶段完成、异常和实际线程统计。
    std::condition_variable m_finished;  // 唤醒唯一的有序提交者。
    std::size_t m_completed = 0;         // 可合并的分段数。
    std::size_t m_workerParts = 0;       // 工作线程算出的分段数。
    std::exception_ptr m_error{};        // 交回调用方的首个阶段异常。
  };
  // 由计算线程运行；每次从一个 Space 取一批任务，在锁外计算并回投。
  void run(std::stop_token stop) {
    while (!stop.stop_requested()) {
      // channel 是本批任务的来源，也是结果回投的目的地；batch 持有取出的消息。
      SpaceChannel* channel = nullptr;
      std::vector<Delivery> batch;
      std::shared_ptr<Batch> stage;
      {
        std::unique_lock lock(m_mutex);
        m_available.wait(lock, stop, [&] {
          if (!m_stages.empty()) {
            stage = std::move(m_stages.front());
            m_stages.pop_front();
            return true;
          }
          // 轮询各通道时使用同一取件时刻 now，最多扫描一遍通道表。
          auto now = Clock::now();
          for (std::size_t i = 0; i < m_channels.size(); ++i) {
            channel = m_channels[m_next];
            m_next = (m_next + 1) % m_channels.size();
            batch = channel->m_mailbox.take(Lane::Background, now, now);
            if (!batch.empty()) {
              return true;
            }
          }
          return false;
        });
      }

      if (stage) {
        stage->compute(true);
        continue;
      }

      for (const auto& item : batch) {
        if (item.m_expired) {
          continue;
        }
        const auto& work = std::get<Work>(item.m_message.m_payload);
        try {
          auto result = Compute(work);
          auto now = Clock::now();
          auto admission = channel->m_mailbox.post(
              {work.m_key.m_entity, now, std::move(result), {}}, now);
          if (admission != Admission::Accepted) {
            LOG_INFO("event=result_enqueue space={} task_tick={} status={}",
                     work.m_key.m_space, work.m_key.m_tick, Name(admission));
          }
        } catch (const std::exception& error) {
          LOG_ERROR("event=compute_failed space={} task_tick={} reason={}",
                    work.m_key.m_space, work.m_key.m_tick, error.what());
        }
      }
    }
  }

  std::vector<SpaceChannel*> m_channels;  // 可领取任务的 Space 通道列表。
  std::size_t m_next = 0;                 // 下次轮询从此通道下标开始。

  // 保护轮询游标并协调队列扫描、等待和唤醒。
  std::mutex m_mutex;
  std::condition_variable_any m_available;  // 空闲线程等待任务或停止请求。

  std::vector<std::jthread> m_threads;          // 计算池拥有的工作线程。
  std::deque<std::shared_ptr<Batch>> m_stages;  // 有界阶段协作队列。
  std::size_t m_width = 0;                      // 允许的最大并行协作宽度。
  bool m_stopping = false;                      // 停机期间执行同步降级。
};

}  // namespace

// GameWorker 的资源所有者，建立 Space 路由并协调各组线程的启停。
class GameWorker::Runtime {
 public:
  // 先建立全部 Space 通道，再启动计算池、Player 分片和 Scene 分片。
  Runtime(const Config& config, const SimulationFactory& create_simulation,
          bool standby, const SceneEconomyFactory& economy) {
    // channels 只借用通道；每个新 channel 的所有权交给按标识索引的路由表。
    std::vector<SpaceChannel*> channels;
    for (const auto& space : config.m_spaces) {
      auto channel = std::make_unique<SpaceChannel>(space, config.m_budgets);
      const auto& limits = config.m_network.m_limits;
      channel->m_delivery = {limits.m_queueEntries, limits.m_queueBytes,
                             limits.m_timeout};
      if (space.m_scene && space.m_scene->m_economyEnabled) {
        if (!economy || !(channel->m_economy = economy(space.m_id)))
          throw std::invalid_argument("economy-enabled map requires a world store");
      }
      // it 定位实际存储的通道，inserted 表示该 Space 标识是否首次出现。
      auto [it, inserted] = m_channels.emplace(space.m_id, std::move(channel));
      if (!inserted) {
        throw std::invalid_argument("duplicate space_id");
      }
      channels.push_back(it->second.get());
    }

    m_compute = std::make_unique<ComputePool>(std::move(channels));
    m_compute->start(config.m_computeThreads);

    // 分片故障时先保存异常，再唤醒等待停机信号的进程主线程。
    auto failed = [this](std::exception_ptr failure) {
      std::lock_guard lock(m_failureMutex);
      m_failure = failure;
      kill(getpid(), SIGTERM);
    };

    for (unsigned i = 0; i < config.m_playerShards; ++i) {
      if (config.m_sessions) {
        auto wake = std::make_shared<ShardWake>();
        auto queue = std::make_unique<PlayerQueue>(
            config.m_budgets[static_cast<std::size_t>(Lane::Control)], wake);
        auto* inbox = queue.get();
        m_players.push_back(std::move(queue));
        m_threads.push_back(StartExecutionShard(
            "PlayerService", i,
            [inbox] {
              return [inbox](TimePoint now) {
                inbox->dispatch(now);
                return TimePoint::max();
              };
            },
            failed, std::move(wake)));
        continue;
      }
      m_threads.push_back(StartExecutionShard(
          "PlayerService", i, [] { return ShardStep{}; }, failed));
    }

    for (unsigned i = 0; i < config.m_sceneShards; ++i) {
      auto wake = std::make_shared<ShardWake>();
      m_sceneWakes.push_back(wake);
      m_threads.push_back(StartExecutionShard(
          "SceneService", i,
          [this, i, create_simulation, standby](lua_State* vm) {
            return initializeScene(i, create_simulation, vm, standby);
          },
          failed, std::move(wake)));
    }
  }

  // 入场请求按稳定的角色身份选择本机执行分片，工作线程释放外部资源后回投。
  AdmissionOutcome enterPlayer(AdmissionRequest request,
                               std::shared_ptr<const PlayerOperation> operation,
                               TimePoint deadline) {
    if (m_players.empty()) {
      return {AdmissionCode::Retry, "player_unavailable"};
    }
    auto& shard = *m_players[request.m_character % m_players.size()];
    return shard.submit(std::move(request), std::move(operation), deadline);
  }

  // 角色号同时确定所属分片和分片内的执行顺序，入场与经济命令共用该顺序。
  AdmissionCode runPlayerJob(Id character, std::function<void()> job,
                             std::size_t payload_bytes, TimePoint deadline) {
    if (m_players.empty()) return AdmissionCode::Retry;
    return m_players[character % m_players.size()]
        ->run(character, std::move(job), payload_bytes, deadline)
        .m_code;
  }

  // 按只读 Space 路由表投递，以入口的单调时刻计量队列年龄。
  Admission post(SpaceId space_id, Id source, Payload payload,
                 std::string trace, InputReply reply = {}) {
    auto it = m_channels.find(space_id);
    if (it == m_channels.end()) {
      return Admission::UnknownSpace;
    }
    const auto* control = std::get_if<std::shared_ptr<SpaceManagement>>(&payload);
    const bool interstep = control && *control &&
                           IsInterstepAction((*control)->m_command.m_action);
    // 用可信绑定分配原有每来源配额，防止一批查询耗尽公共管理源 0 的额度。
    if (interstep && (*control)->m_command.m_members.size() == 1)
      source = (*control)->m_command.m_members.front().m_binding.m_entity;
    const auto now = Clock::now();
    // 记录原始创建时刻。邮箱取得通道锁后再读时钟，排队不能延长有效期。
    const auto admitted = it->second->m_mailbox.post(
        {source, now, std::move(payload), std::move(trace), std::move(reply)});
    if (interstep && admitted == Admission::Accepted)
      m_sceneWakes.at(it->second->m_config.m_shard)->notify();
    return admitted;
  }

  // 在所有者释放实例时完成资源回收。
  ~Runtime() {
    shutdown();
  }

  // 通道表在启动后只读，快照通道负责在锁内复制最近一次提交。
  std::optional<Snapshot> snapshot(SpaceId space_id, Id epoch) const {
    const auto it = m_channels.find(space_id);
    if (it == m_channels.end()) {
      return std::nullopt;
    }
    return epoch ? it->second->routedSnapshot(epoch) : it->second->snapshot();
  }

  // 仅已安装的角色可取得专用名额，路由变化后由场景再次校验。
  std::size_t skillAllowance(SpaceId id, Id epoch, EntityBinding binding) const {
    auto it = m_channels.find(id);
    return it == m_channels.end()
               ? 0
               : it->second->m_mailbox.skillAllowance(epoch, binding);
  }

  // 读取与最近发布状态一致的路由资格。
  Id ownerEpoch(SpaceId space_id) const {
    auto it = m_channels.find(space_id);
    return it == m_channels.end() ? 0 : it->second->ownerEpoch();
  }

  // 采样期间可能发生冻结或换绑，最终投递前只复核身份。
  // 只读查找场景发布的绑定通道，未知场景没有交付资格。
  CombatSource combatSource(SpaceId space_id, Id epoch,
                            EntityBinding binding) const {
    const auto it = m_channels.find(space_id);
    if (it == m_channels.end()) return {};
    return it->second->combatSource(epoch, binding);
  }

  bool matchesObserver(SpaceId space_id, Id epoch, EntityBinding binding) const {
    const auto it = m_channels.find(space_id);
    return it != m_channels.end() && it->second->matchesObserver(epoch, binding);
  }

  // 从不可变的路由表找到观察者所在场的已发布索引。
  std::optional<ObserverView> observe(SpaceId space_id, EntityBinding binding,
                                      Id epoch, std::size_t max_entities) const {
    const auto it = m_channels.find(space_id);
    return it == m_channels.end() ? std::nullopt
                                  : it->second->observe(binding, epoch, max_entities);
  }

  // 完成停机，并将分片保存的异常重新抛给进程入口。
  void stop() {
    shutdown();
    if (m_failure) {
      std::rethrow_exception(m_failure);
    }
  }

 private:
  // 关闭投递，停止计算线程，取消队列积压，最后回收执行分片。
  void shutdown() {
    if (m_threads.empty()) {
      return;
    }

    for (auto& player : m_players) {
      player->close();
    }

    for (auto& [id, channel] : m_channels) {
      channel->m_mailbox.close();
    }

    m_compute->stop();
    for (auto& [id, channel] : m_channels) {
      // 此场清除的条数。
      auto cancelled = channel->m_mailbox.cancelRemaining();
      if (cancelled > 0) {
        LOG_INFO("event=work_cancelled space={} entries={}", id, cancelled);
      }
    }

    for (auto& thread : m_threads) {
      thread.request_stop();
    }
    m_threads.clear();

    for (auto& [id, channel] : m_channels) {
      LOG_INFO("event=space_stop shard={} space={} tick={}",
               channel->m_config.m_shard, id, channel->snapshot().m_tick);
    }
  }

  // 在分片 index 的线程上绑定所属 Space，返回持有该分片状态的步进回调。
  ShardStep initializeScene(unsigned index,
                            const SimulationFactory& create_simulation,
                            lua_State* vm, bool standby) {
    // 所有在本轮装配的 Space 从同一时刻计时，scene 最终由步进回调持有。
    auto scene = std::make_shared<SceneShard>(
        [this](SpaceChannel& channel, Work work, TimePoint now) {
          return m_compute->submit(channel, std::move(work), now);
        });
    std::vector<std::pair<SpaceChannel*, std::unique_ptr<SpaceSimulation>>>
        prepared;
    for (auto& [id, channel] : m_channels) {
      if (channel->m_config.m_shard != index) {
        continue;
      }
      auto simulation = create_simulation ? create_simulation(id) : nullptr;
      if (channel->m_config.m_scene) {
        if (simulation) {
          throw std::invalid_argument(
              "duplicate simulation for configured scene");
        }
        simulation = CreateMapSimulation(vm, id, *channel->m_config.m_scene,
                                         m_compute.get());
      }
      prepared.emplace_back(channel.get(), std::move(simulation));
    }

    // 烘焙资源全部就绪后再设置该分片的首个截止时间，启动 I/O 不产生追帧债务。
    const auto now = Clock::now();
    for (auto& [channel, simulation] : prepared) {
      scene->addSpace(*channel, now, std::move(simulation), standby);
    }

    return [scene = std::move(scene)](TimePoint now) mutable {
      return scene->advance(now);
    };
  }

  // 按标识查找并拥有各场通道。资源按声明的逆序析构，即使后续分片
  // 启动失败，已启动的线程也先退出，最后才释放被它们借用的通道。
  std::map<SpaceId, std::unique_ptr<SpaceChannel>> m_channels;
  std::unique_ptr<ComputePool> m_compute;  // 为各 Scene 分片服务的计算池。
  std::vector<std::unique_ptr<PlayerQueue>> m_players;  // 配置启用的会话分片邮箱。
  std::vector<std::shared_ptr<ShardWake>> m_sceneWakes;  // 与场景分片一一对应。

  std::mutex m_failureMutex;     // 串行化多个分片对运行异常的写入。
  std::exception_ptr m_failure;  // 分片记录的异常，等待线程结束后由 stop 报告。

  // 本 Worker 的 Player 和 Scene 执行线程。
  std::vector<std::jthread> m_threads;
};

GameWorker::GameWorker(const Config& config,
                       SimulationFactory create_simulation, bool standby,
                       SceneEconomyFactory economy)
    : m_economy(std::move(economy)),
      m_runtime(std::make_unique<Runtime>(config, create_simulation, standby,
                                         m_economy)) {}

GameWorker::~GameWorker() = default;

std::optional<Snapshot> GameWorker::snapshot(SpaceId space_id, Id epoch) const {
  return m_runtime->snapshot(space_id, epoch);
}

CombatSource GameWorker::combatSource(SpaceId space_id, Id epoch,
                                      EntityBinding binding) const {
  return m_runtime->combatSource(space_id, epoch, binding);
}

bool GameWorker::matchesObserver(SpaceId space_id, Id epoch,
                                 EntityBinding binding) const {
  return m_runtime->matchesObserver(space_id, epoch, binding);
}

std::optional<ObserverView> GameWorker::observe(SpaceId space_id,
                                                EntityBinding binding,
                                                Id epoch, std::size_t max_entities) const {
  return m_runtime->observe(space_id, binding, epoch, max_entities);
}

Id GameWorker::ownerEpoch(SpaceId space_id) const {
  return m_runtime->ownerEpoch(space_id);
}

AdmissionOutcome GameWorker::enterPlayer(
    AdmissionRequest request, std::shared_ptr<const PlayerOperation> operation,
    TimePoint deadline) {
  return m_runtime->enterPlayer(std::move(request), std::move(operation),
                                deadline);
}

AdmissionCode GameWorker::runPlayerJob(Id character, std::function<void()> job,
                                       std::size_t payload_bytes, TimePoint deadline) {
  return m_runtime->runPlayerJob(character, std::move(job), payload_bytes, deadline);
}

namespace {
// 技能与管理路径共享同一消息计费规则，恢复包已单独计入。
void PrepareCommand(SpaceManagement& request, SpaceCommand command) {
  request.m_bytes += sizeof(SpaceManagement);
  request.m_bytes += command.m_members.capacity() * sizeof(AvatarMember);
  request.m_bytes += command.m_operation.capacity();
  for (const auto& member : command.m_members)
    request.m_bytes += member.m_carry.capacity();
  if (command.m_rules) {
    request.m_bytes += command.m_rules->dynamicBytes();
  }
  request.m_command = std::move(command);
}
}  // namespace

std::size_t GameWorker::skillAllowance(SpaceId space_id, Id epoch,
                                       EntityBinding binding) const {
  return m_runtime->skillAllowance(space_id, epoch, binding);
}

Admission GameWorker::postSkill(
    SpaceId space_id, SpaceCommand command,
    std::function<void(SpaceCommandResult)> done) {
  if (!done || !IsInterstepAction(command.m_action) ||
      command.m_presence != Presence::Skill || command.m_members.size() != 1 ||
      !command.m_members.front().m_carry.empty() || command.m_rules ||
      !command.m_checkpoint.empty())
    return Admission::Invalid;
  auto request = std::make_shared<SpaceManagement>();
  PrepareCommand(*request, std::move(command));
  request->m_skill = std::move(done);
  return m_runtime->post(space_id, 0, std::move(request), {});
}

SpaceCommandResult GameWorker::manageSpace(SpaceId space_id,
                                           SpaceCommand command) {
  auto request = std::make_shared<SpaceManagement>();
  if (command.m_action == SpaceAction::Restore) {
    auto image = std::make_shared<checkpoint::SpaceImage>();
    if (command.m_checkpoint.empty() ||
        !image->ParseFromString(command.m_checkpoint)) {
      return {.m_error = "invalid checkpoint encoding"};
    }
    // 接管只在恢复入口追齐旧代尚未执行的世界记录，运行中的场景不参与。
    if (!DrainCombat(Clock::now() + std::chrono::seconds(2),
                     {.m_space = space_id}))
      return {.m_error = "previous owner settlement pending"};
    if (std::getenv("GODOGS_MINING")) {
      // 原检查点可能早于最后一条已经接管的世界事件。禁止安装半份现场。
      try {
        auto port = std::atomic_load(&g_combatPort);
        if (!port) return {.m_error = "combat service unavailable"};
        auto facts = port->recoverScene(space_id, command.m_epoch);
        if (facts.empty()) return {.m_error = "scene recovery pending"};
        image->mutable_godogs_world()->set_recovery_json(std::move(facts));
      } catch (const std::exception&) {
        return {.m_error = "scene recovery unavailable"};
      }
    }
    request->m_bytes = image->SpaceUsedLong();
    request->m_image = std::move(image);
    std::string{}.swap(command.m_checkpoint);
  } else if (!command.m_checkpoint.empty()) {
    return {.m_error = "unexpected checkpoint"};
  } else if (command.m_action == SpaceAction::Activate &&
             command.m_epoch == 1 && std::getenv("GODOGS_MINING")) {
    // 新场没有恢复包，也必须在第一步前取得世界投影。重复激活不会覆盖活跃现场。
    try {
      auto port = std::atomic_load(&g_combatPort);
      if (!port) return {.m_error = "combat service unavailable"};
      request->m_initialWorld = port->recoverScene(space_id, command.m_epoch);
      if (request->m_initialWorld.empty())
        return {.m_error = "initial world not ready"};
      request->m_bytes += request->m_initialWorld.capacity();
    } catch (const std::exception&) {
      return {.m_error = "initial world unavailable"};
    }
  }
  PrepareCommand(*request, std::move(command));
  auto done = request->m_reply.get_future();
  const auto admission = m_runtime->post(space_id, 0, request, {});
  if (admission != Admission::Accepted) {
    return {.m_error = Name(admission)};
  }
  if (done.wait_for(std::chrono::seconds(3)) != std::future_status::ready) {
    return {.m_error = "unknown"};
  }
  auto result = done.get();
  // 快照依赖事实可靠接收。切换资产写权仍须等相关资产真正提交。
  const auto action = request->m_command.m_action;
  const auto until = Clock::now() + std::chrono::seconds(2);
  if (result.m_ok && action == SpaceAction::Checkpoint) {
    auto port = std::atomic_load(&g_combatPort);
    if ((port && !port->recorded(space_id, result.m_epoch,
                                 request->m_combatThrough, until)) ||
        (!port && request->m_combatThrough))
      return {.m_error = "combat receipt still pending"};
  }
  if (result.m_ok &&
      (action == SpaceAction::Freeze || action == SpaceAction::DepartAvatar) &&
      !DrainCombat(until, {.m_space = space_id}))
    return {.m_error = "economic events still pending"};
  if (result.m_ok && request->m_image &&
      (request->m_command.m_action == SpaceAction::Checkpoint ||
       request->m_command.m_action == SpaceAction::Freeze)) {
    result.m_checkpoint = request->m_image->SerializeAsString();
  }
  return result;
}

void GameWorker::stop() {
  m_runtime->stop();
}

Admission GameWorker::bindEntity(SpaceId space_id, BindEntity request) {
  const Id epoch = ownerEpoch(space_id);
  if (!epoch || (request.m_ownerEpoch && *request.m_ownerEpoch != epoch)) {
    return Admission::UnknownSpace;
  }
  request.m_ownerEpoch = epoch;
  const auto source = request.m_binding.m_entity;
  return m_runtime->post(space_id, source, std::move(request), {});
}

Admission GameWorker::postInput(SpaceId space_id, ControlInput input,
                                std::string trace, InputReply reply) {
  if (!input.m_ownerEpoch || input.m_ownerEpoch != ownerEpoch(space_id)) {
    return Admission::UnknownSpace;
  }
  const auto source = input.m_binding.m_entity;
  return m_runtime->post(space_id, source, std::move(input), std::move(trace),
                         std::move(reply));
}

Admission GameWorker::postAction(SpaceId space_id, CombatAction action,
                                 InputReply reply) {
  if (!action.m_ownerEpoch || action.m_ownerEpoch != ownerEpoch(space_id)) {
    return Admission::UnknownSpace;
  }
  const auto source = action.m_binding.m_entity;
  return m_runtime->post(space_id, source, std::move(action), {},
                         std::move(reply));
}

}  // namespace pop
