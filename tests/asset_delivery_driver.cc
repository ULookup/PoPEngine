// 隔离验收进程按部署的角色桶启停正式消息泵，标准输入关闭即回收其 Broker 与数据库线程。
#include <iostream>

#include "services/assets/delivery.h"

// 启动身份由用例指定，等待明确退出信号以模拟同一订阅上不同的 Player 持有者。
int main(int argc, char** argv) {
  if (argc != 2) return 1;
  auto delivery = pop::StartAssetDelivery(argv[1]);
  if (!delivery) return 2;
  std::cin.get();
  return 0;
}
