-- 世界分片按游戏服务的稳定申请号保存换图身份、状态、水位与交接快照。
CREATE TABLE IF NOT EXISTS avatar_transfer (
  transfer_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  character_id BIGINT UNSIGNED NOT NULL,
  source_space BIGINT UNSIGNED NOT NULL,
  target_space BIGINT UNSIGNED NOT NULL,
  old_epoch BIGINT UNSIGNED NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL DEFAULT 0,
  state ENUM('REQUESTED','PREPARING','COPYING','COMMITTED','ACTIVATED','CANCELLED') NOT NULL,
  active_character BIGINT UNSIGNED GENERATED ALWAYS AS
    (IF(state IN ('PREPARING','COPYING','COMMITTED'),character_id,NULL)) STORED,
  UNIQUE(active_character), INDEX(source_space,state), INDEX(target_space,state),
  INDEX(character_id,source_space,session_epoch),
  spawn_x FLOAT NOT NULL DEFAULT 0, spawn_y FLOAT NOT NULL DEFAULT 0, spawn_z FLOAT NOT NULL DEFAULT 0,
  recovery_digest CHAR(64) CHARACTER SET ascii, carry JSON, reason VARCHAR(64) NOT NULL DEFAULT '',
  operator_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin NOT NULL DEFAULT '',
  audit_reason VARBINARY(256) NOT NULL DEFAULT '',
  created_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6)
) ENGINE=InnoDB;
CREATE OR REPLACE VIEW avatar_transfer_result AS
SELECT transfer_id,JSON_OBJECT('transfer_id',transfer_id,'character',character_id,'source',source_space,
  'target',target_space,'old_epoch',old_epoch,'session',session_epoch,'state',state,'reason',reason,
  'x',spawn_x,'y',spawn_y,'z',spawn_z,'carry',carry,'digest',recovery_digest) AS result
FROM avatar_transfer;
