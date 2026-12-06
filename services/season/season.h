// Platform 读取榜单与个人邮件，Player 持有者在本地角色分片提交附件领取。
#pragma once

#include <cstdint>
#include <memory>
#include <string_view>

#include "season.pb.h"

namespace pop {
// 在有界业务执行器内查询，角色身份由已认证的服务器会话提供。
season::SeasonReply SeasonPlatform(const season::SeasonRequest& request,
                                   std::uint64_t character_id);
// 由角色持有者提交，事务同时检查账号、会话及实例代次。
season::SeasonReply SeasonClaim(const season::SeasonRequest& request,
                                std::uint64_t account_id,
                                std::uint64_t character_id,
                                std::uint64_t session_epoch,
                                std::string_view instance,
                                std::uint64_t owner_epoch);
// 负责已提交的积分、授权与领取确认的持久投递。
class SeasonDelivery {
 public:
  // 停止并回收有界 I/O 线程，未确认投递由下次启动恢复。
  virtual ~SeasonDelivery() = default;
};
// Platform 使用 false，GameWorker 使用 true；部署提供 POP_SEASON_AMQP_URI
// 后启用。
std::unique_ptr<SeasonDelivery> StartSeasonDelivery(bool player);
}  // namespace pop
