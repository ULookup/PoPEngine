// 声明控制面辅助进程使用的数据库、目录与对象存储适配入口。

#pragma once

#include <span>
#include <string>
#include <string_view>

namespace pop {

// 读取服务配置；缺少必填变量时以变量名报告错误。
std::string ClusterEnv(const char* name, const char* fallback = nullptr);

// 按表读取主库或调用事务过程，返回原 JSON 结果；提交回包丢失报告结果未知。
std::string WorldCommand(std::string_view command, const std::string& request);

// 在 etcd 建立有租约的注册和候选资格，或更新有版本的目录项。
void RunDirectory(std::span<char*> args, const std::string& value);

// 从 S3 读取或写入有界恢复包，凭据由 AWS SDK 的提供链获取。
void RunObjects(std::string_view command, const std::string& digest,
                const std::string& data);

}  // namespace pop
