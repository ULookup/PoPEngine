// Control 的后台线程轮询到期的匹配席位请求，每次最多提交一个组的预约或释放。
#include "services/community/control.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <string_view>

#include "engine/core/log.h"
#include "services/assets/repository.h"

namespace pop {
namespace {
// 稳态空队列短暂等待，容量不足的匹配由数据库保存独立重试时间。
constexpr auto POLL_INTERVAL = std::chrono::milliseconds(100);

// 只在发现实际请求后查询候选资格。世界事务同时校验本次任期与租约。
bool ApplyNext(const std::string& holder,
               const std::function<Id(const std::string&)>& read_candidate) {
  const auto match = AssetScalar(
      AssetDomain::World,
      "SELECT COALESCE((SELECT match_id FROM community_match WHERE state IN "
      "('RESERVING','CANCELLING') AND retry_at<=NOW(6) ORDER BY retry_at,"
      "match_id LIMIT 1),0)",
      {});
  if (match == "0") return false;
  const auto revision = read_candidate(holder);
  if (!revision) return false;
  const auto candidate = std::to_string(revision);
  const auto term = AssetScalar(
      AssetDomain::World,
      "SELECT COALESCE((SELECT control_term FROM control_guard WHERE "
      "shard_id=1 AND holder_instance_id=? AND candidate_revision=? AND "
      "expires_at>SYSDATE(6)),0)",
      {holder, candidate});
  if (term == "0") return false;
  const auto outcome =
      AssetScalar(AssetDomain::World, "CALL pop_community_seats(?,?,?,?)",
                  {match, holder, candidate, term});
  if (outcome == "control_fenced") return false;
  if (outcome != "pending") {
    LOG_INFO("event=match_seats match={} term={} outcome={}", match, term,
             outcome);
  }
  return true;
}
}  // namespace

std::jthread StartCommunityControl(
    std::string holder, std::function<Id(const std::string&)> read_candidate) {
  const auto* enabled = std::getenv("POP_COMMUNITY_MATCH");
  if (!enabled || std::string_view(enabled) != "1") return {};
  return std::jthread([holder = std::move(holder),
                       read = std::move(read_candidate)](std::stop_token stop) {
    std::mutex mutex;
    std::condition_variable_any wake;
    bool reported = false;
    while (!stop.stop_requested()) {
      try {
        const bool processed = ApplyNext(holder, read);
        reported = false;
        if (processed) continue;
      } catch (const std::exception&) {
        if (!reported)
          LOG_ERROR("event=match_control_wait reason=authority_unavailable");
        reported = true;
      }
      std::unique_lock lock(mutex);
      wake.wait_for(lock, stop, POLL_INTERVAL, [] { return false; });
    }
  });
}
}  // namespace pop
