// 在 Platform 有界业务线程执行已选角色的请求。连接号标识一次物理连接。
#pragma once

#include <string_view>

#include "engine/core/types.h"

namespace pop::community {
class Command;
class Result;
}  // namespace pop::community

namespace pop {

// 使用已校验的角色及连接执行操作，返回持久结果或当前在线频道的收件。
void ExecuteCommunity(Id character, std::string_view connection,
                      const community::Command& command,
                      community::Result& result);

// 关闭该连接建立的在线订阅。新连接的订阅有独立身份，进程失联时租期回收。
void DisconnectCommunity(Id character, std::string_view connection);
}  // namespace pop
