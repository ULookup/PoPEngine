// 从单个绑定已提交的事件序列中恢复发布边界。首次派发和历史补发共用。
#pragma once

#include <cstddef>

#include "engine/core/types.h"
#include "realtime.pb.h"

namespace pop {

// 两次发布即使属于同一移动步，也不能拼成一份视野或一批事件。
inline bool SamePublication(const wire::ScenePublication& left,
                            const wire::ScenePublication& right) {
  return left.owner_epoch() == right.owner_epoch() &&
         left.revision() == right.revision() &&
         left.logical_ms() == right.logical_ms() &&
         left.through_event() == right.through_event();
}

// 截止号按接收者计算。先看完整历史再截取网络页，不能把页尾当作批末。
// end 存放已扫描区间的右端点，按顺序填充输出时每个元素只扫描一次。
inline void CopyPublishedEvent(const auto& events, Id first, std::size_t index,
                               std::size_t& end, wire::CombatEvent& event) {
  const auto& original = *events[index];
  if (end <= index) {
    end = index + 1;
    while (end < events.size() &&
           SamePublication(original.publication(), events[end]->publication()))
      ++end;
  }
  event = original;
  event.set_event_seq(first + index);
  event.mutable_publication()->set_through_event(first + end - 1);
}

}  // namespace pop
