-- 按交接号返回持久化的进度、恢复位置与写权隔离证据。

CREATE OR REPLACE VIEW cluster_transfer AS
SELECT transfer_id, JSON_OBJECT(
  'transfer_id',transfer_id,'space',space_id,'source',source_instance,
  'target',target_instance,'old_epoch',old_epoch,'new_epoch',new_epoch,
  'state',state,'tick',cutover_tick,'digest',recovery_digest,
  'schema',state_schema,'evidence',fencing_evidence) AS result
FROM space_transfer;
