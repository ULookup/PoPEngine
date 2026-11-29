// 在控制线程和 Scene 之间移交已解析的管理请求与不可变恢复包。
#pragma once

#include <future>
#include <memory>

#include "engine/scene/space_command.h"
#include "space_checkpoint.pb.h"

namespace pop {

// 控制通道持有一次请求，分片完成应用后通过 promise 唤醒序列化线程。
struct SpaceManagement {
  SpaceCommand m_command;  // 已在调用线程准备的控制参数。
  std::shared_ptr<const checkpoint::SpaceImage> m_image;  // 输入或返回的状态。
  std::size_t m_bytes = 0;                   // 入队时固定的参数占用预算。
  std::promise<SpaceCommandResult> m_reply;  // 分片处理结果。
};

}  // namespace pop
