// Platform 在本地完成角色归属查询与通用资产事务。Worker 只能提交业务命令。
#include <cstdlib>
#include <string>

#include "asset_store.grpc.pb.h"
#include "engine/net/wire_frame.h"
#include "engine/session/platform_rpc.h"
#include "services/assets/assets.h"
#include "services/assets/repository.h"

namespace pop {
namespace {
// 通用购买、道具消耗和归属查询保留旧请求身份及资产版本。
class Assets final : public session::AssetStore::Service {
 public:
  // 是否启用了需要消息投递的通用资产功能。
  explicit Assets(bool enabled) : m_assetsEnabled(enabled) {}

  // 不向 Worker 分发数据库或 Broker 设置。
  grpc::Status Describe(grpc::ServerContext*, const session::StoreHello*,
                        session::StoreFeatures* out) override {
    out->set_assets_enabled(m_assetsEnabled);
    return grpc::Status::OK;
  }

  // 读取当前分片真正拥有该角色的运行时实例。
  grpc::Status Owner(grpc::ServerContext*, const session::OwnerRequest* in,
                     session::OwnerResult* out) override {
    if (!in->character() || in->worker().empty())
      return grpc::Status::CANCELLED;
    try {
      const auto instance = AssetScalar(
          AssetDomain::Directory,
          "SELECT COALESCE((SELECT owner_instance_id FROM player_owner_guard "
          "WHERE character_id=? AND active),IF(EXISTS(SELECT 1 FROM "
          "player_worker_drain WHERE instance_id=?),'#',''))",
          {std::to_string(in->character()), in->worker()});
      if (instance == "#")
        out->set_draining(true);
      else
        out->set_instance(instance);
      return grpc::Status::OK;
    } catch (const std::exception&) {
      return {grpc::StatusCode::UNAVAILABLE, "owner unavailable"};
    }
  }

  // 业务参数与会话代次必须同时有效。事务失败时不推断扣款结果。
  grpc::Status Execute(grpc::ServerContext* ctx,
                       const session::AssetOperation* command,
                       wire::AssetReceipt* out) override {
    if (command->worker().empty() || !command->has_input() ||
        ctx->IsCancelled())
      return grpc::Status::CANCELLED;
    const auto& instance = command->worker();
    const auto* input = &command->input();
    const auto kind = input->operation();
    const bool query =
        kind == wire::PURCHASE_QUERY || kind == wire::ITEM_USE_QUERY;
    const bool use = kind == wire::ITEM_USE || kind == wire::ITEM_USE_QUERY;
    const auto& data = input->command();
    const AssetRequest request{.m_account = input->account(),
                               .m_character = input->character(),
                               .m_sessionEpoch = input->session_epoch(),
                               .m_request = data.request_id(),
                               .m_product = data.product_id(),
                               .m_quantity = data.quantity()};
    const auto space = input->space();
    const auto generation = input->generation();
    out->set_request_id(request.m_request);
    if (!m_assetsEnabled && !(query && std::getenv("GODOGS_MINING"))) {
      out->set_status(wire::ASSET_BUSY);
      return grpc::Status::OK;
    }
    if ((!query && !use && kind != wire::PURCHASE) || !request.m_account ||
        !request.m_character || !request.m_sessionEpoch || !request.m_request ||
        !space || !generation ||
        (query ? (request.m_quantity || request.m_product)
               : (!request.m_quantity || !request.m_product))) {
      out->set_status(wire::ASSET_REJECTED);
      return grpc::Status::OK;
    }
    try {
      AssetResult result;
      const auto epoch =
          ActivateAssetOwner(request.m_account, request.m_character,
                             request.m_sessionEpoch, instance);
      if (!epoch) {
        result.m_code = AssetCode::Stale;
      } else if (use) {
        result = query ? QueryItemUse(request, instance, epoch)
                       : UseItem(request, instance, epoch, space, generation);
      } else {
        result = query ? QueryPurchase(request, instance, epoch)
                       : Purchase(request, instance, epoch);
      }
      out->set_status(ToAssetStatus(result.m_code));
      out->set_operation_id(result.m_purchaseId);
      out->set_balance(result.m_balance);
      out->set_item_count(result.m_count);
      out->set_progress(ToItemProgress(result.m_useProgress));
    } catch (const std::exception&) {
      out->set_status(wire::ASSET_UNKNOWN);
    }
    return grpc::Status::OK;
  }

 private:
  const bool m_assetsEnabled;  // 本 Platform 的可靠投递状态。
};
}  // namespace

// 仅内部监听器可持有，生命周期长于所有在途请求。
std::unique_ptr<grpc::Service> MakeAssetStore(bool enabled) {
  return std::make_unique<Assets>(enabled);
}

std::string PlatformOwner(Id character, const std::string& instance,
                          std::chrono::system_clock::time_point deadline) {
  session::OwnerRequest request;
  request.set_character(character);
  request.set_worker(instance);
  auto stub = session::AssetStore::NewStub(PlatformChannel());
  const auto owner = AwaitPlatform<session::OwnerResult>(
      [&](auto* ctx, auto* cq) { return stub->AsyncOwner(ctx, request, cq); },
      deadline);
  if (owner.draining()) throw std::runtime_error("player draining");
  return owner.instance();
}
}  // namespace pop
