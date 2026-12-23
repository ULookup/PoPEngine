// 场景线程在既有动作提交点计算有界属性、限时状态和被动修正。此处不分配任务或执行存储。
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace pop {

// 生命等整数属性先扩大精度再限幅，避免加法溢出。两种属性均要求上限非负。
inline constexpr int ChangeAttribute(int current, int delta, int maximum) {
  return static_cast<int>(std::clamp<std::int64_t>(
      static_cast<std::int64_t>(current) + delta, 0, maximum));
}

// 体力等连续属性保留小数，发布给观察者时再按协议量化。
inline constexpr float ChangeAttribute(float current, float delta, float maximum) {
  return std::clamp(current + delta, 0.f, maximum);
}

// 只延长截止时刻，兼容仅保存结束 Tick 的场景检查点。
template <class Stamp>
constexpr void ExtendEffect(Stamp& until, Stamp candidate) {
  until = std::max(until, candidate);
}

// 单个限时状态。时间类型由场景指定，模拟步与单调时钟不能混用。
template <class Stamp>
struct EffectWindow {
  Stamp m_begin{};  // 生效时刻，包含该时刻。
  Stamp m_end{};    // 失效时刻，不包含该时刻。

  // 只读判定，观察者查询不会改变状态。
  constexpr bool active(Stamp now) const {
    return m_begin <= now && now < m_end;
  }

  // 使用本次裁定的窗口，包含尚未到达生效点的预定状态。
  constexpr void replace(Stamp begin, Stamp end) {
    m_begin = begin;
    m_end = end;
  }

  // 立即生效的同类状态重复施加时，已生效的窗口取较晚的截止点。
  constexpr void extend(Stamp now, Stamp end) {
    if (active(now)) ExtendEffect(m_end, end);
    else replace(now, end);
  }

  // 中断、失联或成功消费时撤销，避免新动作继承上次的保护。
  constexpr void clear() { *this = {}; }
};

// 记录施加方与其动作原号。缺少可信来源时使用零，不能把查询请求号当作命中来源。
struct BuffSource {
  std::uint64_t m_entity = 0;   // 施加方实体。
  std::uint64_t m_request = 0;  // 施加方原动作请求号。
};

// 每个角色按连续枚举值维护固定槽位，场景线程独占。每类所有层共用同一截止点。
template <class Kind, class Stamp, std::size_t Count = static_cast<std::size_t>(Kind::Count)>
class BuffSet {
 public:
  // 保存最近一次施加的来源。刷新或延长只改变截止点。
  struct Entry {
    EffectWindow<Stamp> m_window;  // 生效区间。
    BuffSource m_source;           // 最近一次成功施加的来源。
    unsigned m_stacks = 0;         // 剩余层数，零表示空槽或已失效。
  };

  // 取最近一次的裁定，包括自然到期后仍需发布的原始截止点。
  const Entry& get(Kind kind) const { return m_entries.at(static_cast<std::size_t>(kind)); }

  // 尚未生效、已消费和已到期的状态都不能参与本步战斗。
  bool active(Kind kind, Stamp now) const {
    const auto& entry = get(kind);
    return entry.m_stacks && entry.m_window.active(now);
  }

  // 新一轮从一层开始。重叠施加时使用新窗口，默认同类覆盖，显式指定上限才会叠加。
  void apply(Kind kind, Stamp begin, Stamp end, BuffSource source = {}, unsigned limit = 1) {
    if (!limit || end <= begin) return;
    auto& entry = m_entries.at(static_cast<std::size_t>(kind));
    entry.m_stacks = active(kind, begin) ? std::min(entry.m_stacks, limit - 1) + 1 : 1;
    entry.m_window.replace(begin, end);
    entry.m_source = source;
  }

  // 重设生效中状态的截止点，不增加层数，不复活已过期的效果。
  bool refresh(Kind kind, Stamp now, Stamp end) {
    if (end <= now || !active(kind, now)) return false;
    m_entries.at(static_cast<std::size_t>(kind)).m_window.m_end = end;
    return true;
  }

  // 同类延长只取更晚的截止点。
  bool extend(Kind kind, Stamp now, Stamp end) {
    if (!active(kind, now) || end <= get(kind).m_window.m_end) return false;
    m_entries.at(static_cast<std::size_t>(kind)).m_window.extend(now, end);
    return true;
  }

  // 消费一层，尚未生效的预定窗口不能被提前消耗。
  bool consume(Kind kind, Stamp now) {
    if (!active(kind, now)) return false;
    --m_entries.at(static_cast<std::size_t>(kind)).m_stacks;
    return true;
  }

  // 动作中止时移除指定类型，包括尚未开始的预定状态。
  void remove(Kind kind) { m_entries.at(static_cast<std::size_t>(kind)) = {}; }

  // 自然到期只归零层数，不改动作收势及原单查询依赖的截止时刻。
  void expire(Stamp now) {
    for (auto& entry : m_entries)
      if (entry.m_window.m_end <= now) entry.m_stacks = 0;
  }

  // 生命周期结束，撤销所有状态及其来源记录。
  void clear() { m_entries = {}; }

 private:
  std::array<Entry, Count> m_entries{};  // 按状态类型索引，无跨角色共享。
};

// 一次触发只对应一个目标的一段效果。监听器只读属性、修改本次结果，不能回写角色。
// 请求重投仍由原动作记录和事务决定去重，事件本身不持有角色、会话或外部资源。
template <class Trigger, class Attributes, class Result>
class PassiveEvent {
 public:
  // 每类被动在同一事件内使用固定编号。按规则表的顺序执行，最多 64 类。
  struct Rule {
    Trigger m_trigger;  // 触发条件。
    unsigned m_slot;    // 从零开始的被动编号，同源重复挂载只应用一次。
    void (*m_apply)(const Attributes&, Result&);  // 只计算这一段的修正。
  };

  // 由权威场景提供触发类型和未经被动修正的初值。
  constexpr PassiveEvent(Trigger trigger, Result initial)
      : m_trigger(trigger), m_result(initial) {}

  // 可依次派发到多个来源的规则表，同一编号在整个事件内只处理一次。
  template <std::size_t Size>
  Result dispatch(const Attributes& attributes, const std::array<Rule, Size>& rules) {
    for (const auto& rule : rules) {
      if (rule.m_trigger != m_trigger || rule.m_slot >= 64) continue;
      const auto mask = std::uint64_t{1} << rule.m_slot;
      if (m_applied & mask) continue;
      m_applied |= mask;
      rule.m_apply(attributes, m_result);
    }
    return m_result;
  }

 private:
  Trigger m_trigger;           // 当前事件类型。
  Result m_result;             // 本次事件累计的修正结果。
  std::uint64_t m_applied{};   // 本次事件已经应用的被动集合。
};

}  // namespace pop
