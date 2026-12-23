// 声明市场交易协调与角色分片执行器，数据库和 Broker I/O 仅在业务后台执行。
#pragma once

#include <memory>
#include <string>

#include "engine/core/types.h"
#include "market.pb.h"

namespace pop {
// 通过当前会话的角色身份处理一次市场请求，返回持久状态或明确的重试语义。
market::Result ExecuteMarket(Id character, const market::Command& command);

// 进程持有自己的市场消息执行器，析构后相应的数据库与 Broker 调用已结束。
class MarketWorker {
 public:
  // 停止本实例的消息投递与角色资产执行。
  virtual ~MarketWorker() = default;
};

// Platform 只凭交易域主写连接协调两个分片，回执按原订单与参与方指令核验。
std::unique_ptr<MarketWorker> StartMarketCoordinator();

// 显式启用市场后恢复本桶的预留、释放与交割。空实例供 Platform 按当前
// 写权轮转双方，非空时仅处理指定 Worker 持有的角色。
std::unique_ptr<MarketWorker> StartMarketWorker(const std::string& instance);
}  // namespace pop
