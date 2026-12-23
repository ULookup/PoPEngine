// 业务快照与历史战斗原单共用的字段解码。
#pragma once

#include <google/protobuf/message.h>
#include <yaml-cpp/yaml.h>
#include "engine/core/types.h"

namespace pop {
// 将事务的 JSON 读取到私有快照。整数不经过浮点，物品实例号与原单号完整保留。
inline void ReadInventory(const YAML::Node& row, google::protobuf::Message& message) {
  using Field = google::protobuf::FieldDescriptor;
  const auto* fields = message.GetDescriptor();
  const auto* writer = message.GetReflection();
  for (const auto& pair : row) {
    const auto* field = fields->FindFieldByName(pair.first.as<std::string>());
    if (!field || pair.second.IsNull()) continue;
    const auto& value = pair.second;
    if (field->is_repeated()) {
      // 部分 MySQL JSON 变量传入 JSON_OBJECT 时被编码为字符串。
      const auto list = value.IsScalar() ? YAML::Load(value.as<std::string>()) : value;
      if (!list.IsSequence()) continue;
      for (const auto& item : list) {
        if (field->cpp_type() == Field::CPPTYPE_MESSAGE)
          ReadInventory(item, *writer->AddMessage(&message, field));
        else if (field->cpp_type() == Field::CPPTYPE_INT32)
          writer->AddInt32(&message, field, item.as<int>());
      }
    } else if (field->cpp_type() == Field::CPPTYPE_UINT64)
      writer->SetUInt64(&message, field, value.as<Id>());
    else if (field->cpp_type() == Field::CPPTYPE_INT32)
      writer->SetInt32(&message, field, value.as<int>());
    else if (field->cpp_type() == Field::CPPTYPE_FLOAT)
      writer->SetFloat(&message, field, value.as<float>());
    else if (field->cpp_type() == Field::CPPTYPE_STRING)
      writer->SetString(&message, field, value.as<std::string>());
  }
}

}  // namespace pop
