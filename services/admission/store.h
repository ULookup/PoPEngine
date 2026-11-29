// 在角色和世界分片的私有过程结果与入场状态之间转换，只供业务执行线程使用。
#pragma once

#include <yaml-cpp/yaml.h>

#include "services/admission/admission.h"

namespace pop {
// 账号、角色、请求、Space 均为正数，连接标识须来自 Gateway 的随机生成器。
bool ValidAdmission(const AdmissionRequest& request);

// 将主写库返回的确定、暂时或未知结果映射到内部 RPC 的完成语义。
AdmissionOutcome ReadAdmissionResult(const YAML::Node& value);
}  // namespace pop
