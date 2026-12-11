-- 按交接号记录源和目标实例、归属代次、冻结证据与恢复包。

CREATE TABLE IF NOT EXISTS space_transfer (
  transfer_id VARCHAR(96) PRIMARY KEY,
  space_id BIGINT UNSIGNED NOT NULL,
  source_instance VARCHAR(96) NOT NULL,
  target_instance VARCHAR(96) NOT NULL,
  old_epoch BIGINT UNSIGNED NOT NULL,
  new_epoch BIGINT UNSIGNED NOT NULL,
  state ENUM('PREPARING','COPYING','FROZEN','COMMITTED','ACTIVATED','CLEANED','CANCELLED') NOT NULL,
  state_schema SMALLINT UNSIGNED NOT NULL DEFAULT 1,
  cutover_tick BIGINT UNSIGNED,
  recovery_digest CHAR(64),
  fencing_evidence JSON,
  FOREIGN KEY(space_id) REFERENCES space_guard(space_id)
) ENGINE=InnoDB DEFAULT CHARSET=ascii COLLATE=ascii_bin;
