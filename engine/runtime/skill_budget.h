// 网关、技能调度器和场景各自持有一份额度。调用方在同一把锁下申请和归还。
#pragma once

#include <cstddef>
#include <limits>
#include <map>
#include <tuple>

#include "engine/core/types.h"

namespace pop {

// 只有已验证的控制绑定可以扩展独立额度。共享额度始终受原条数和字节限制。
class SkillBudget {
 public:
  // 场景、承载代次、角色、实体代次、会话代次。
  using Binding = std::tuple<SpaceId, Id, Id, Id, Id>;

 private:
  // 一个控制绑定或整个共享区的在途占用。
  struct Usage {
    std::size_t m_count = 0;  // 尚未归还的条数。
    std::size_t m_bytes = 0;  // 按入队时记录的大小累计。

    // 降低上限不会撤销已有请求，也不能让剩余字节数下溢。
    bool take(std::size_t entries, std::size_t limit, std::size_t bytes) {
      if (m_count >= entries || m_bytes > limit || bytes > limit - m_bytes)
        return false;
      ++m_count;
      m_bytes += bytes;
      return true;
    }
  };
  using Reservations = std::map<Binding, Usage>;

 public:
  // 随请求移交的凭据。最终持有者归还一次，不能跨预算表使用。
  class Permit {
   public:
    // 未取得额度时保持为空。
    Permit() = default;
    // 是否已经为该请求计费。
    explicit operator bool() const { return m_bytes != 0; }

   private:
    friend class SkillBudget;
    // 保存原始计费项，换绑后迟到的回调仍能准确归还。
    Permit(Reservations::iterator owner, std::size_t bytes)
        : m_owner(owner), m_bytes(bytes) {}
    Reservations::iterator m_owner{};  // end 表示占用共享区。
    std::size_t m_bytes = 0;           // 此请求计费的字节数。
  };

  // 独立额度按原配置的平均单条字节数折算，绑定没有在途请求时不占表项。
  SkillBudget(std::size_t entries, std::size_t bytes,
              std::size_t max_bindings = std::numeric_limits<std::size_t>::max())
      : m_entries(entries),
        m_bytes(bytes),
        m_maxBindings(max_bindings),
        m_unit(entries ? bytes / entries : 0) {}
  // 在途凭据指向本表，禁止复制或搬移。
  SkillBudget(const SkillBudget&) = delete;
  SkillBudget& operator=(const SkillBudget&) = delete;

  // allowance 为调用方核对该绑定后的保留条数。零只允许使用共享区。
  Permit acquire(const Binding& binding, std::size_t allowance,
                 std::size_t bytes) {
    if (!bytes) return {};
    if (allowance && m_unit) {
      constexpr auto MAX_BYTES = std::numeric_limits<std::size_t>::max();
      const auto limit = allowance > MAX_BYTES / m_unit ? MAX_BYTES
                                                       : allowance * m_unit;
      if (bytes <= limit) {
        auto it = m_reserved.find(binding);
        if (it == m_reserved.end() && m_reserved.size() < m_maxBindings)
          it = m_reserved.try_emplace(binding).first;
        if (it != m_reserved.end() && it->second.take(allowance, limit, bytes))
          return {it, bytes};
      }
    }
    if (m_shared.take(m_entries, m_bytes, bytes))
      return {m_reserved.end(), bytes};
    return {};
  }

  // 最后一条请求归还时同步回收该绑定的独立计数。
  void release(Permit& permit) {
    if (!permit) return;
    const auto it = permit.m_owner;
    auto& usage = it == m_reserved.end() ? m_shared : it->second;
    usage.m_bytes -= permit.m_bytes;
    permit = {};
    if (!--usage.m_count && it != m_reserved.end()) m_reserved.erase(it);
  }

 private:
  const std::size_t m_entries;      // 共享区条数上限。
  const std::size_t m_bytes;        // 共享区字节上限。
  const std::size_t m_maxBindings;  // 接入层可按物理连接数限制绑定表。
  const std::size_t m_unit;         // 每条独立额度对应的字节数。
  Usage m_shared;                   // 没有保留或保留不足的请求共用。
  Reservations m_reserved;          // 只记录占用独立额度的控制绑定。
};

}  // namespace pop
