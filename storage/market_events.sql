-- 安装市场协调域和角色域共用的可靠投递记录，认领者离开事务后才等待 Broker。
CREATE TABLE IF NOT EXISTS market_outbox (
  event_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  recipient BIGINT UNSIGNED NOT NULL,
  body JSON NOT NULL,
  sent BOOLEAN NOT NULL DEFAULT FALSE,
  failed_attempts INT UNSIGNED NOT NULL DEFAULT 0, quarantined BOOLEAN NOT NULL DEFAULT FALSE,
  lease_epoch BIGINT UNSIGNED NOT NULL DEFAULT 0,
  due_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
  KEY market_relay(sent,quarantined,due_at)
) ENGINE=InnoDB;

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_market_claim()
SQL SECURITY INVOKER
BEGIN
  DECLARE eid VARCHAR(96);
  DECLARE message JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT event_id INTO eid FROM market_outbox WHERE NOT sent AND NOT quarantined AND due_at<=NOW(6)
    ORDER BY due_at,event_id LIMIT 1 FOR UPDATE SKIP LOCKED;
  IF eid IS NOT NULL THEN
    UPDATE market_outbox SET lease_epoch=lease_epoch+1,
      due_at=TIMESTAMPADD(SECOND,5,NOW(6)) WHERE event_id=eid;
    SELECT JSON_OBJECT('epoch',lease_epoch,'body',CAST(body AS CHAR))
      INTO message FROM market_outbox WHERE event_id=eid;
  END IF;
  COMMIT;
  SELECT IFNULL(message,'null');
END//
DELIMITER ;

DELIMITER //
-- 发布确认仅推进相同认领代次，进程退出后原信封仍可重发。
CREATE PROCEDURE IF NOT EXISTS pop_market_confirm(IN eid VARCHAR(96),IN claimed BIGINT UNSIGNED, IN confirmed BOOLEAN)
SQL SECURITY INVOKER
BEGIN
  UPDATE market_outbox SET sent=confirmed,
    quarantined=(NOT confirmed AND failed_attempts>=7),
    due_at=TIMESTAMPADD(MICROSECOND,(25000+RAND()*25000)*POW(2,LEAST(failed_attempts,8)),NOW(6)),
    failed_attempts=failed_attempts+IF(confirmed,0,1)
    WHERE event_id=eid AND lease_epoch=claimed AND NOT sent AND NOT quarantined;
  SELECT ROW_COUNT();
END//
DELIMITER ;

DELIMITER //
-- 修复 Broker 路由后按原事件号解除隔离，消费者继续使用原事务幂等键。
CREATE PROCEDURE IF NOT EXISTS pop_market_replay(IN eid VARCHAR(96))
SQL SECURITY INVOKER
BEGIN
  UPDATE market_outbox SET quarantined=FALSE,failed_attempts=0,sent=FALSE,
    due_at=NOW(6),lease_epoch=lease_epoch+1 WHERE event_id=eid AND (quarantined OR sent);
  SELECT ROW_COUNT();
END//
DELIMITER ;
