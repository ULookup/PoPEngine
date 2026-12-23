// Control 根据单个 Space 最近一轮工作量建议调整一块区域的计算位置。
// 原场景仍持有模拟提交权，负责核对代次、版本并在安全点安装新放置。
#pragma once

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <array>
#include <cstdint>

#include "region.grpc.pb.h"

namespace pop {

// 每次仅使用请求快照。节点 0 是场景本机，其他编号按 peers 声明顺序排列。
class RegionBalance final : public region::Placement::Service {
 public:
  // owner 与 work 按同一分区顺序排列。场景已在约两秒的窗口内累计角色步数
  // 和加权车辆物理步数，Control 不再加权，也不将其解释为 CPU 占用率。
  grpc::Status Balance(grpc::ServerContext*, const region::Load* load,
                       region::Layout* layout) override {
    const auto count = load->owner_size();
    const auto workers = load->workers();
    if (!load->space() || !load->epoch() || !load->revision() || workers < 2 ||
        workers > MAX_WORKERS || count < 1 || count > MAX_REGIONS ||
        load->work_size() != count)
      return {grpc::StatusCode::INVALID_ARGUMENT, "invalid region load"};

    // 单区计数是 uint32，节点合计最多 256 项，求和和比例比较均用 64 位。
    std::array<std::uint64_t, MAX_WORKERS> totals{};
    for (int i = 0; i < count; ++i) {
      const auto owner = load->owner(i);
      if (owner >= workers)
        return {grpc::StatusCode::INVALID_ARGUMENT, "invalid region owner"};
      totals[owner] += load->work(i);
    }
    // 版本回显用于场景识别迟到建议。只有场景成功切换后才能递增版本。
    layout->set_revision(load->revision());
    layout->mutable_owner()->CopyFrom(load->owner());

    // 移动一个区域要降低全局峰值，源必须是唯一最忙节点。
    // 对同一区域，最空闲节点作为目标能使迁移后的峰值最小。
    std::uint32_t source = 0;
    std::uint32_t target = 0;
    for (std::uint32_t i = 1; i < workers; ++i) {
      if (totals[i] > totals[source]) source = i;
      if (totals[i] < totals[target]) target = i;
    }
    const auto peak = totals[source];
    std::uint64_t other = 0;
    for (std::uint32_t i = 0; i < workers; ++i)
      if (i != source) other = std::max(other, totals[i]);
    if (other == peak) return grpc::Status::OK;

    // 等效时优先搬动较轻区域，再按分区序号取首项，避免同报表得出不同建议。
    auto best = peak;
    int selected = -1;
    for (int i = 0; i < count; ++i) {
      if (load->owner(i) != source || !load->work(i)) continue;
      const auto work = load->work(i);
      const auto next = std::max({other, peak - work, totals[target] + work});
      if (next < best ||
          (next == best && selected >= 0 && work < load->work(selected))) {
        best = next;
        selected = i;
      }
    }
    const auto gain = peak - best;
    if (selected >= 0 && gain >= MIN_SAVED_STEPS &&
        gain * 100 >= peak * MIN_SAVED_PERCENT)
      layout->set_owner(selected, target);
    return grpc::Status::OK;
  }

 private:
  static constexpr int MAX_REGIONS = 256;           // 与场景配置上限一致。
  static constexpr std::uint32_t MAX_WORKERS = 64;  // 包含场景本机。
  // 过滤短暂越界与轻微波动。10 步约等于单角色在 20 Hz 下半秒的工作量。
  static constexpr std::uint64_t MIN_SAVED_STEPS = 10;
  static constexpr std::uint64_t MIN_SAVED_PERCENT = 20;  // 峰值至少下降 20%。
};

}  // namespace pop
