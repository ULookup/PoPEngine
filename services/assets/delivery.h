// 管理资产消息泵，所有 Broker 和数据库等待位于基础设施线程。
#pragma once

#include <memory>
#include <string>

namespace pop {
// 析构时先停止接收新任务，再等待现有有界 I/O 完成。
class AssetDelivery {
 public:
  // 停止并回收本实例所拥有的消息传递线程。
  virtual ~AssetDelivery() = default;
};

// 读取当前 World 和角色分片的连接配置。未配置 AMQP URI 时返回空指针。
// 空实例供 Platform 按角色库当前归属投递，非空时只处理该 Worker 持有的角色。
std::unique_ptr<AssetDelivery> StartAssetDelivery(const std::string& instance);
}  // namespace pop
