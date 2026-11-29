// 集群控制脚本通过本地子进程调用 SDK；每次调用有独立连接和输入预算。

#include "tools/cluster/store.h"

#include <array>
#include <iostream>
#include <stdexcept>

// 根据子命令选择适配器。标准输入和输出承载原始内容，诊断单独输出。
int main(int argc, char** argv) {
  try {
    if (argc < 3) throw std::runtime_error("missing store command");
    constexpr std::size_t MAX_INPUT_BYTES = 8 * 1024 * 1024;
    std::array<char, 8192> chunk;
    std::string data;
    while (std::cin.read(chunk.data(), chunk.size()) || std::cin.gcount()) {
      data.append(chunk.data(), std::cin.gcount());
      if (data.size() > MAX_INPUT_BYTES) {
        throw std::runtime_error("store input exceeds budget");
      }
    }
    std::string_view family = argv[1];
    if (family == "db" && argc == 3) {
      std::cout << pop::WorldCommand(argv[2], data);
    } else if (family == "dir") {
      pop::RunDirectory(std::span(argv + 2, argc - 2), data);
    } else if (family == "s3" && argc == 3 &&
               std::string_view(argv[2]) == "init") {
      pop::RunObjects("init", "", {});
    } else if (family == "s3" && argc == 4) {
      pop::RunObjects(argv[2], argv[3], data);
    } else {
      throw std::runtime_error("invalid store arguments");
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
