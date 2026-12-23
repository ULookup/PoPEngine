// 同一逻辑地图的区域调度。分区内的运动与车辆可以异机执行，结果只由场景提交。
#pragma once

#include <cmath>
#include <future>
#include <map>
#include <optional>
#include <vector>

#include "engine/scene/region_port.h"
#include "godogs/courtyard.h"
#include "godogs/region_simulation.h"

namespace pop::haul {

// 由 Scene 采样一次，在本地重算时仍使用相同的移动限制。
struct MotionLimits {
  float m_cap = 99.f;      // 当前水平速度上限，单位米每秒。
  bool m_sprint = true;    // 本步是否可以疾跑。
  bool m_jump = true;      // 本步是否可以起跳。
  bool m_stagger = false;  // 失衡期间不应用动作位移。
  bool m_aiming = false;   // 当前举枪瞄准。
};

// 只在所属场景线程调用。输入由上次发布的位置选区，跨界后从下一步开始交接。
class RegionStep {
 public:
  // 在空间激活和安全点采纳调度建议。没有区域配置时继续原单服逻辑。
  bool begin(SpaceId space, Id epoch, Tick tick, TimePoint now);
  // 步前采样时刻，防止网络时间改变技能的移动上限。
  TimePoint now() const { return m_now; }
  // 复制当前步的控制意图，保留跳跃边沿和纵向速度。
  void enqueue(const auto& actor, const ControlInput* input, float jog,
               bool carrying, MotionLimits limits) {
    const auto& p = actor.m_position;
    auto& frame = batch(p);
    auto* walker = frame.add_walkers();
    auto* body = walker->mutable_body();
    const auto& binding = actor.m_binding;
    body->set_id(binding.m_entity);
    body->set_generation(binding.m_generation);
    body->set_session(binding.m_sessionEpoch);
    body->set_x(p.m_x);
    body->set_y(p.m_y);
    body->set_z(p.m_z);
    body->set_seq(actor.m_inputSeq);
    body->set_view(actor.m_motion.m_view);
    body->set_velocity(actor.m_motion.m_velocity);
    body->set_jump(actor.m_motion.m_jump);
    const auto& foot = actor.m_foot;
    body->set_yaw(foot.m_yaw);
    body->set_pitch(foot.m_pitch);
    body->set_flags(foot.m_flags);
    body->set_target(foot.m_target);
    body->set_progress(foot.m_progress);
    body->set_interaction(foot.m_interaction);
    walker->set_jog_step(jog);
    walker->set_carrying(carrying);
    walker->set_cap(limits.m_cap);
    walker->set_sprint(limits.m_sprint);
    walker->set_can_jump(limits.m_jump);
    if (input) {
      walker->set_input(input->m_state.data(), input->m_state.size());
      walker->set_input_seq(input->m_seq);
    }
    m_reach = std::max(m_reach, jog);
  }
  // 只把会影响本区域碰撞的邻区角色复制到本区只读列表。
  void block(Id id, Position position);
  // 分派各个有人的区域。角色拥有的资产始终留在 Platform。
  void dispatch(const wire::VehiclePose* car,
                const wire::VehiclePose* reserved);
  // 不阻塞分片。收齐本阶段后才允许发布或开始下一阶段。
  bool collect(bool urgent);

  // 不采用陈旧代次、错误的输入或已被更早提交的角色占据的位置。
  bool apply(auto& actor, const ControlInput* input, auto allowed) const {
    const auto it = m_bodies.find(actor.m_binding.m_entity);
    if (it == m_bodies.end()) return false;
    const auto& result = it->second;
    const auto& b = *result.m_body;
    const Position p{b.x(), b.y(), b.z()};
    if (b.generation() != actor.m_binding.m_generation ||
        b.session() != actor.m_binding.m_sessionEpoch ||
        b.seq() != (input ? input->m_seq : actor.m_inputSeq) ||
        !std::isfinite(b.y()) || !std::isfinite(b.yaw()) ||
        !std::isfinite(b.pitch()) || !std::isfinite(b.view()) ||
        !std::isfinite(b.velocity()) ||
        !(std::hypot(b.x() - actor.m_position.m_x,
                     b.z() - actor.m_position.m_z) <= m_reach + .001f))
      return false;
    if ((p.m_x != actor.m_position.m_x || p.m_z != actor.m_position.m_z) &&
        !allowed(p))
      return false;
    actor.m_position = p;
    actor.m_inputSeq = b.seq();
    actor.m_motion.m_view = b.view();
    actor.m_motion.m_velocity = b.velocity();
    actor.m_motion.m_jump = b.jump();
    auto& foot = actor.m_foot;
    foot.m_yaw = b.yaw();
    foot.m_pitch = b.pitch();
    foot.m_flags = b.flags();
    foot.m_target = b.target();
    foot.m_progress = b.progress();
    foot.m_interaction = b.interaction();
    if (g_regions->tracing())
      g_regions->trace({result.m_batch->key(), result.m_batch->worker(), b.id(),
                        b.x(), b.z(), b.seq(), 0, 0});
    return true;
  }
  // 车根决定全车所在分区，完整车辆许可、车仓和所有乘员一起过界。
  void drive(const wire::VehiclePose& pose, Position angular, Drive drive,
             const std::map<Id, Position>& walkers);
  // 只写物理字段。回传的座位、车仓和控制版本没有独立写权。
  std::optional<Chassis> truck(const wire::VehiclePose& pose);
  // 重新提车和切换场景时丢弃之前的求解器引用。
  void resetVehicle(Id car) { m_previous.erase(car); }

 private:
  // 尚未收回的有界任务。超时后不再读旧 promise。
  struct Pending {
    region::Key m_key;                    // 场景提交凭据。
    Id m_vehicle = 0;                     // 车辆阶段还须匹配原请求指定的车。
    std::vector<Id> m_ids;                // 预期返回角色序列。
    std::future<region::Result> m_reply;  // 区域线程独占工作副本。
  };
  // 一条通过本次请求身份核验的角色结果。
  struct BodyResult {
    const region::Body* m_body;     // 指向本阶段留存的批次，无需逐人复制。
    const region::Result* m_batch;  // 同区角色共享进程和步号。
  };
  // 为所在区域建立本次步进批次。
  region::Batch& batch(Position p);
  // 投递本阶段的任务并记录最晚采纳时刻。
  void flush();
  // 收集本轮工作量并在下一个非实时窗口向 Control 请求分配建议。
  void balance();
  region::Key m_key;                       // 同一地图本步的公共身份。
  TimePoint m_now{}, m_deadline{};         // 采样时刻及回投期限。
  std::vector<unsigned> m_owners, m_work;  // 各区域当前执行者和窗口工作量。
  std::future<region::Layout> m_layout;    // 可选的 Control 建议。
  std::map<Id, region::Batch> m_batches;   // 当前阶段按区域聚合。
  std::vector<Pending> m_jobs;             // 每区一个徒步批，每辆车一个物理批。
  std::map<Id, region::Result> m_results;  // 徒步结果按区域保留至本步结束。
  std::map<Id, BodyResult> m_bodies;       // 步行提交前缓存。
  float m_reach = 0;                       // 本步最大水平位移，米。
  // 只复用同一车辆、区域内已经提交的上一物理步。
  struct Solver {
    Id m_region, m_state;
    Tick m_tick;
  };
  std::map<Id, region::Result> m_cars;  // 各车的物理结果。
  std::map<Id, Solver> m_previous;      // 上次提交凭据，闲置一帧即移除。
  unsigned m_failures = 0;              // 限制异常日志频率。
};
}  // namespace pop::haul
