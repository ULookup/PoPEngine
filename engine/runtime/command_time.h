// 按已安装的场景时钟把输入目标步换算为本机单调时刻，限制客户端提前量。
#pragma once

#include <chrono>
#include <cstdint>

#include "engine/core/types.h"

namespace pop {

// 限制在收件前后各一个固定步内。调用方还须按首个未读取步或未封闭毫秒裁剪。
// 先限制差值再做时间运算，网络提供的无符号大步号不能使时钟溢出。
inline TimePoint CommandTime(TimePoint received, TimePoint next_boundary,
                             Tick next_tick, Tick command_tick,
                             std::uint32_t command_ms) {
  if (!command_tick || !next_tick || command_ms >= TICK_STEP.count())
    return received;
  const auto delta = command_tick >= next_tick ? command_tick - next_tick
                                               : next_tick - command_tick;
  const auto distance = received >= next_boundary ? received - next_boundary
                                                  : next_boundary - received;
  if (delta > static_cast<Tick>(distance / TICK_STEP) + 2) return received;
  const auto offset = TICK_STEP * static_cast<Milliseconds::rep>(delta);
  const auto target = (command_tick < next_tick ? next_boundary - offset
                                                : next_boundary + offset) +
                      Milliseconds(command_ms);
  return target >= received - TICK_STEP && target <= received + TICK_STEP
             ? target
             : received;
}

}  // namespace pop
