-- 保存世界分片控制任期与租约，并初始化尚未持有租约的守卫行。

CREATE TABLE IF NOT EXISTS control_guard (
  shard_id TINYINT UNSIGNED PRIMARY KEY,
  holder_instance_id VARCHAR(96) NOT NULL DEFAULT '',
  candidate_revision BIGINT UNSIGNED NOT NULL DEFAULT 0,
  control_term BIGINT UNSIGNED NOT NULL DEFAULT 0,
  expires_at DATETIME(6) NOT NULL
) ENGINE=InnoDB DEFAULT CHARSET=ascii COLLATE=ascii_bin;
INSERT IGNORE INTO control_guard(shard_id,expires_at) VALUES(1,'2000-01-01');
