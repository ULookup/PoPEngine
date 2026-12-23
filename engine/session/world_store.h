// Platform 登记世界业务服务，Worker 的后台业务执行器通过异步 RPC 取得结果。
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "engine/core/types.h"
#include "engine/spatial/spatial_map.h"
#include "godogs/foot_state.h"
#include "world_store.grpc.pb.h"

namespace pop {

// 此服务只注册到 Platform 的内部监听器。
std::unique_ptr<grpc::Service> MakeWorldStore();

// 提交现场资格和原操作，返回供 Scene 安装的受信业务视图。
wire::MiningReply PlatformTrade(const session::CharacterPresence& call,
                                const wire::MiningReply& eligibility);

// 只读本人的业务视图，首次初始化及到期推进由调用者走完整交易路径。
wire::MiningReply PlatformPlayerView(const session::CharacterPresence& call);

// 仅实际离场时传入生命摘要；首次查询不要求角色已有有效场景绑定。
session::PresenceState PlatformPresence(const session::CharacterPresence& call,
                                        const std::string& instance,
                                        Presence op, Position position,
                                        const FootState& stance,
                                        std::string_view offline);

// 本次离场的护送结算必须确定完成，超时后按原号重试。
bool PlatformEscortLeave(const session::CharacterPresence& call);

// 1 表示提交，0 表示明确拒绝，-1 表示需要继续查询，通信失败抛异常。
int PlatformTruck(const session::CharacterPresence& call,
                  const wire::VehiclePose& car, Id destination_epoch);

// 仅在经济邮箱执行器调用。单次请求可包含独立的生命周期、道具决定和恢复查询。
session::EconomyPage PlatformSyncEconomy(const session::EconomySync& request);

}  // namespace pop
