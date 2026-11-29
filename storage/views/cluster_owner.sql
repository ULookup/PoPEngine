-- 按 Space 查询生效归属、放置意图及可恢复的检查点。

CREATE OR REPLACE VIEW cluster_owner AS
SELECT space_id, JSON_OBJECT(
  'space',space_id,'instance',worker_instance_id,'epoch',owner_epoch,
  'transfer_id',COALESCE(pending_transfer,latest_cancel,last_transfer),
  'pending',pending_transfer,'tick',checkpoint_tick,'digest',checkpoint_digest,
  'checkpoint_epoch',checkpoint_epoch,'release_id',active_release,
  'placement_seq',placement_seq,'desired',desired_instance) AS result
FROM space_guard;
