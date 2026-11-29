# 把样例 MovementConfig 文本送入当前构建使用的 protoc，原子发布二进制配置。
get_filename_component(schema_dir "${SCHEMA}" DIRECTORY)
execute_process(
  COMMAND "${PROTOC}" "-I${schema_dir}" --encode=pop.rules.MovementConfig "${SCHEMA}"
  INPUT_FILE "${SOURCE}" OUTPUT_FILE "${OUTPUT}.tmp"
  COMMAND_ERROR_IS_FATAL ANY)
file(RENAME "${OUTPUT}.tmp" "${OUTPUT}")
