-- 按稳定操作号记录样例命令的参数、提交结果和聚合版本。

CREATE TABLE IF NOT EXISTS sample_operation (
  operation_id BIGINT UNSIGNED PRIMARY KEY,
  aggregate_id BIGINT UNSIGNED NOT NULL,
  delta BIGINT UNSIGNED NOT NULL,
  version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  value BIGINT UNSIGNED NOT NULL DEFAULT 0,
  committed_at_ms BIGINT UNSIGNED NOT NULL DEFAULT 0,
  INDEX sample_history (aggregate_id, version)
) ENGINE=InnoDB;
