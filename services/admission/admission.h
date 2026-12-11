// 声明角色分片、世界席位与权威 Scene 的入场接口，由独立业务 RPC 线程调用。
#pragma once

#include <functional>
#include <string>

#include "engine/core/types.h"
#include "engine/spatial/spatial_map.h"

namespace pop {

class GameWorker;

// Gateway 据已消费票据设置账号，为每条受控连接独立分配连接标识。
struct AdmissionRequest {
  Id m_account;              // 已认证的账号标识。
  Id m_character;            // 角色分片中稳定的角色标识。
  SpaceId m_space;           // 游戏方许可且已配置席位的目标场。
  Id m_request;              // 本角色范围的稳定请求号。
  std::string m_connection;  // Gateway 生成的 32 位小写十六进制连接身份。
  bool m_reconnect;          // 新连接是否申请接替此角色的现有会话。
  Id m_match = 0;            // 首次匹配入场对应组局号，普通入场与重连为零。
  std::string m_playerInstance{};  // 本次调用实际执行的角色 Worker。
};

// 世界协调器在事务中读取的实际归属和为该角色预留的位姿。
struct AdmissionRoute {
  std::string m_instance{};   // 该场当前 GameWorker 启动实例 UUID。
  Id m_ownerEpoch = 0;        // 整场承载代次。
  EntityBinding m_binding{};  // 玩家控制的 Avatar、生命周期和会话代次。
  Position m_spawn{};         // 游戏配置的初次出生位置，单位米。
  Tick m_tick = 0;            // 已确认场景绑定的发布 Tick。
  bool m_durableEffects = false;  // 所属 Scene 可提交持久效果。
};

// 每个子调用都有独立完成点，只有 Player 的 Ready 可用于安装连接路由。
enum class AdmissionCode {
  Ready,     // 当前步骤成功。
  Rejected,  // 已确定拒绝，可以向调用方报告原因。
  Retry,     // 暂时不能推进；按原请求号继续。
  Unknown    // 跨进程或持久写入结果未知；只可用原请求继续。
};

// 可通过同一请求重取的结果。成功时包含本阶段已知的权威路由字段。
struct AdmissionOutcome {
  AdmissionCode m_code = AdmissionCode::Unknown;  // 当前步骤的完成状态。
  std::string m_reason{};                         // 可记录的固定原因。
  AdmissionRoute m_route{};                       // 当前路由及发布边界。
};

// RPC 适配器按 request 和 route 将步骤发送给负责该操作的服务。
using AdmissionCall = std::function<AdmissionOutcome(const AdmissionRequest&,
                                                     const AdmissionRoute&)>;

// 固定于 Player 监听器的业务操作，后台线程借此运行数据库与跨进程步骤。
using PlayerOperation =
    std::function<AdmissionOutcome(const AdmissionRequest&)>;

// 独立选角，核验账号目录后提交新的会话代次。返回零表示确定拒绝。
Id SelectPlayer(const AdmissionRequest& request);

// 在角色主写库核对连接与选角或入场代次，返回当前持久会话代次，失效时为零。
Id CurrentPlayerEpoch(const AdmissionRequest& request, Id epoch);

// 在角色分片验证归属、串行分配代次，再预约席位并在所属 Scene 安装绑定。
// finish 和 cancel 均核对同一预约；结果未知时保留请求以便按原号继续。
AdmissionOutcome EnterPlayer(const AdmissionRequest& request,
                             const AdmissionCall& reserve,
                             const AdmissionCall& attach,
                             const AdmissionCall& finish,
                             const AdmissionCall& cancel);

// Control 持有者从活动归属中预约或复用一个席位，返回目标和游戏方出生点。
AdmissionOutcome ReserveSeat(const std::string& holder,
                             const AdmissionRequest& request,
                             const AdmissionRoute& route,
                             Id candidate_revision);

// Scene 已安装并发布绑定后完成席位，或在确定拒绝的情况下撤销准备。
AdmissionOutcome FinishSeat(const std::string& holder,
                            const AdmissionRequest& request,
                            const AdmissionRoute& route, bool cancel,
                            Id candidate_revision);

// 在受信 Worker 端核对目标实例和承载代次，等待绑定的发布边界。
AdmissionOutcome AttachScene(GameWorker& worker, const std::string& instance,
                             const AdmissionRequest& request,
                             const AdmissionRoute& route);

}  // namespace pop
