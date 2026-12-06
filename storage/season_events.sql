-- 在当前业务分片保存赛季和邮件事件。Broker 发布确认后才推进投递状态。
CREATE TABLE IF NOT EXISTS season_event (
  event_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  character_id BIGINT UNSIGNED NOT NULL,
  kind ENUM('install','revoke','ready','revoked','claimed') NOT NULL,
  payload JSON NOT NULL,
  claim_epoch BIGINT UNSIGNED NOT NULL DEFAULT 0,
  attempts INT UNSIGNED NOT NULL DEFAULT 0,
  state ENUM('READY','SENT','QUARANTINED') NOT NULL DEFAULT 'READY',
  due_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
  KEY due_event(state,due_at)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS season_inbox (
  event_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  character_id BIGINT UNSIGNED NOT NULL,
  processed_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6)
) ENGINE=InnoDB;

DELIMITER //
-- 一个 relay 认领一条事件，认领过期后可用同一业务标识恢复。
CREATE PROCEDURE IF NOT EXISTS pop_season_next()
SQL SECURITY INVOKER
BEGIN
  DECLARE eid VARCHAR(96);
  DECLARE result JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT event_id INTO eid FROM season_event
    WHERE state='READY' AND due_at<=NOW(6)
    ORDER BY due_at,event_id LIMIT 1 FOR UPDATE SKIP LOCKED;
  IF eid IS NOT NULL THEN
    UPDATE season_event SET claim_epoch=claim_epoch+1,
      due_at=TIMESTAMPADD(SECOND,15,NOW(6)) WHERE event_id=eid;
    SELECT JSON_OBJECT('epoch',claim_epoch,'id',event_id,'who',character_id,
      'kind',kind,'body',CAST(payload AS CHAR)) INTO result FROM season_event
      WHERE event_id=eid;
  END IF;
  COMMIT;
  SELECT IFNULL(result,'null');
END//

-- 发布失败保留业务标识，超出预算的事件可经原标识重放。
CREATE PROCEDURE IF NOT EXISTS pop_season_sent(IN eid VARCHAR(96),
    IN epoch_value BIGINT UNSIGNED, IN ok BOOLEAN)
SQL SECURITY INVOKER
BEGIN
  UPDATE season_event SET state=IF(ok,'SENT',IF(attempts>=7,'QUARANTINED','READY')),
    due_at=TIMESTAMPADD(MICROSECOND,(25000+RAND()*25000)*POW(2,LEAST(attempts,8)),NOW(6)),
    attempts=attempts+1 WHERE event_id=eid AND claim_epoch=epoch_value AND state='READY';
  SELECT ROW_COUNT();
END//

CREATE PROCEDURE IF NOT EXISTS pop_season_replay(IN eid VARCHAR(96))
SQL SECURITY INVOKER
BEGIN
  UPDATE season_event SET state='READY',attempts=0,claim_epoch=claim_epoch+1,
    due_at=NOW(6) WHERE event_id=eid AND state IN ('QUARANTINED','SENT');
  SELECT ROW_COUNT();
END//
DELIMITER ;
