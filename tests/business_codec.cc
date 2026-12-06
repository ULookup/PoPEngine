// 供无界面验收驱动转换公共业务 JSON 与正式 Protobuf 载荷，消息经真实网关传输。
#include <google/protobuf/util/json_util.h>

#include <iostream>
#include <iterator>
#include <string>

#include "business.pb.h"

// 从标准输入读取一条完整消息，输出编码的请求或解码后的回执。
int main(int argc, char** argv) {
  if (argc != 2) return 1;
  const std::string input{std::istreambuf_iterator<char>(std::cin), {}};
  std::string output;
  if (std::string(argv[1]) == "encode") {
    pop::business::Request message;
    if (!google::protobuf::util::JsonStringToMessage(input, &message).ok() ||
        !message.SerializeToString(&output))
      return 2;
  } else {
    pop::business::Reply message;
    google::protobuf::util::JsonPrintOptions options;
    options.preserve_proto_field_names = true;
    if (!message.ParseFromString(input) ||
        !google::protobuf::util::MessageToJsonString(message, &output, options)
             .ok())
      return 3;
  }
  std::cout << output;
}
