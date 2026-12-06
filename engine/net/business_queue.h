// 每个公共服务使用独立的有界任务队列。只有业务线程执行数据库与远程调用。
#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

#include "engine/net/transport.h"

namespace pop {
namespace business {
class Request;
}  // namespace business

// 公共业务预算按服务划分，聊天与匹配互不占用执行队列。
enum class PublicService : std::size_t {
  Social,       // 好友、邀请、队伍与公会。
  Chat,         // 在线频道收发。
  Match,        // 队列、接受与预约查询。
  Mail,         // 个人邮件及附件授权。
  Market,       // 市场订单及结算进度。
  Leaderboard,  // 排名、周期封存和赛季结算查询。
  Count         // 固定服务数，供分配队列。
};

// 根据具体领域命令选择队列，玩家与可信游戏服务各走其授权入口。
PublicService ServiceFor(const business::Request& request);

// 一个服务拥有一个执行线程，预算计入已受理但尚未完成的任务。
class BusinessQueue {
 public:
  // 队列条数、字节和最长排队时间取自部署设置。
  explicit BusinessQueue(NetLimits limits);
  // 异步受理；回调参数为真时才可开始业务。满队列返回 false。
  bool submit(std::size_t bytes, std::function<void(bool)> task);

 private:
  // 回调拥有请求值及结果投递目标，连接可以先于回调结束。
  struct Work {
    std::size_t m_bytes;               // 本项占用预算。
    TimePoint m_deadline;              // 最迟开始时间。
    std::function<void(bool)> m_task;  // 执行或报告受理前超时。
  };
  // 回调期间释放队列锁，停止时归还有界队列中等待项的完成通知。
  void run(std::stop_token stop);

  NetLimits m_limits;                  // 此服务独享的受理预算。
  std::mutex m_mutex;                  // 保护队列和在途计费。
  std::condition_variable_any m_wake;  // 唤醒业务线程。
  std::deque<Work> m_pending;          // 已受理的请求按顺序执行。
  std::size_t m_bytes = 0;             // 已受理总字节。
  std::size_t m_count = 0;             // 已受理总条数。
  std::jthread m_thread;               // 在其依赖之前退出。
};
}  // namespace pop
