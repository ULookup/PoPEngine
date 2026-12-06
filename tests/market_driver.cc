// 隔离双角色分片测试经正式市场入口取得订单或启停角色消息执行器。
#include <google/protobuf/util/json_util.h>

#include <iostream>
#include <string>

#include "services/market/market.h"

// worker 模式以标准输入关闭模拟恢复，命令模式只打印客户端可见的业务结果。
int main(int argc, char** argv) {
  if (argc != 3) return 1;
  if (std::string(argv[1]) != "command") {
    auto receiver = std::string(argv[1]) == "coordinator"
                        ? pop::StartMarketCoordinator()
                        : pop::StartMarketWorker(argv[2]);
    if (!receiver) return 2;
    std::cin.get();
    return 0;
  }
  pop::market::Command command;
  std::string data;
  std::getline(std::cin, data);
  if (!google::protobuf::util::JsonStringToMessage(data, &command).ok())
    return 3;
  const auto result = pop::ExecuteMarket(std::stoull(argv[2]), command);
  data.clear();
  if (!google::protobuf::util::MessageToJsonString(result, &data).ok())
    return 4;
  std::cout << data << '\n';
}
