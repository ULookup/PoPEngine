-- 记录 Space 的生效归属、交接状态、期望放置和检查点边界。

CREATE TABLE IF NOT EXISTS space_guard (
  space_id BIGINT UNSIGNED PRIMARY KEY,
  worker_instance_id VARCHAR(96) NOT NULL,
  owner_epoch BIGINT UNSIGNED NOT NULL,
  pending_transfer VARCHAR(96),
  last_transfer VARCHAR(96),
  latest_cancel VARCHAR(96),
  checkpoint_epoch BIGINT UNSIGNED NOT NULL DEFAULT 0,
  checkpoint_tick BIGINT UNSIGNED NOT NULL DEFAULT 0,
  checkpoint_digest CHAR(64),
  active_release VARCHAR(96),
  placement_seq BIGINT UNSIGNED NOT NULL DEFAULT 1,
  desired_instance VARCHAR(96) NOT NULL
) ENGINE=InnoDB DEFAULT CHARSET=ascii COLLATE=ascii_bin;
