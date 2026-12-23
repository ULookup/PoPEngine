// Worker 后台通过这些接口访问 Platform 持久状态，场景执行线程不调用这些接口。
#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "services/admission/admission.h"

namespace grpc {
class Service;
}

namespace pop {
namespace business {
class Reply;
}
namespace season {
class SeasonRequest;
}
struct AvatarMember;
struct FootState;
enum class SpaceAction;

// 仅无会话的独立集群管理进程允许直接使用旧控制存储。
bool PlatformEnabled();

// 构造 Platform 的内部角色存储端点。
std::unique_ptr<grpc::Service> MakeCharacterStore();

// 核验原会话并更新角色持久写权。返回零时禁止继续操作。
Id PlatformActivateAssetOwner(Id account, Id character, Id session_epoch,
                              const std::string& instance);

// 按原领取请求复核角色、会话、资产写权并提交附件。
business::Reply PlatformClaimMail(const AdmissionRequest& request, Id epoch,
                                  const season::SeasonRequest& command);

// 角色入场事务阶段。预约和场景绑定仍由 Worker 协调。
enum class EntryPhase {
  Begin,   // 新开或恢复原请求。
  Finish,  // 席位已确认。
  Cancel   // 已确定拒绝且完成预约清理。
};

// 一次存储步骤的结果，恢复场景时沿用原连接与代次。
struct PlayerProgress {
  AdmissionOutcome m_outcome{};                // 存储层给出的确定状态。
  Id m_epoch = 0;                              // 本次或待恢复的会话代次。
  std::optional<AdmissionRequest> m_previous;  // 先前未结束的入场。
};

// 每个步骤都是独立短事务，未知结果只按原请求重试。
PlayerProgress PlatformPlayerStep(EntryPhase phase,
                                  const AdmissionRequest& request,
                                  const std::string& reason = {});

// 复核目标席位。如需恢复离场姿态，调用方传入待写入的 stance。
bool PlatformVerifySeat(const AdmissionRequest& request,
                        const AdmissionRoute& route, FootState* stance);

// WorkerAdmin 已验证命令属于当前进程，再由世界库确认所属承载和交接阶段。
struct AuthorityRead {
  SpaceAction m_action;     // 所需授权，拒绝未定义的管理操作。
  SpaceId m_space;          // 当前空间。
  std::string m_instance;   // 进程启动身份。
  Id m_epoch;               // 当前承载代次。
  std::string m_operation;  // 仅换图和迁移需要交接号。
  bool m_members = false;   // 激活时是否重建持久席位。
  Id m_after = 0;           // 上页已读取的最大角色标识。
};

// 接管成员按角色标识分页，避免恢复时一次传送整场。
inline constexpr std::size_t AUTHORITY_PAGE_SIZE = 32;

// 授权失败抛出异常，调用方不得在失去授权时继续执行管理动作。
std::vector<AvatarMember> PlatformAuthority(const AuthorityRead& query);
}  // namespace pop
