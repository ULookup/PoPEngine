-- 保存样例事件的投递状态、认领代次和重试时间。

CREATE TABLE IF NOT EXISTS sample_outbox (
  event_id BIGINT UNSIGNED PRIMARY KEY,
  state TINYINT UNSIGNED NOT NULL DEFAULT 0 COMMENT '0 开放，1 已发布，2 隔离',
  available_at DATETIME(3) NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
  generation BIGINT UNSIGNED NOT NULL DEFAULT 0,
  attempt BIGINT UNSIGNED NOT NULL DEFAULT 0,
  INDEX sample_due (state, available_at, event_id),
  FOREIGN KEY (event_id) REFERENCES sample_operation(operation_id)
) ENGINE=InnoDB;
