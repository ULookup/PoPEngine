-- 在当前资产生产域安装持久事件、认领代次和订阅去重。调用方已选择角色或世界分片。
CREATE TABLE IF NOT EXISTS asset_outbox (
  event_id VARCHAR(80) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  event_type VARCHAR(32) CHARACTER SET ascii NOT NULL,
  destination ENUM('WORLD','PLAYER','AUDIT') NOT NULL,
  character_id BIGINT UNSIGNED NOT NULL,
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  aggregate_version BIGINT UNSIGNED NOT NULL,
  payload JSON NOT NULL,
  state ENUM('READY','SENT','QUARANTINED') NOT NULL DEFAULT 'READY',
  claim_epoch BIGINT UNSIGNED NOT NULL DEFAULT 0,
  attempts INT UNSIGNED NOT NULL DEFAULT 0,
  due_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
  committed_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
  KEY asset_relay(state,due_at)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS asset_inbox (
  event_id VARCHAR(80) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  processed_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6)
) ENGINE=InnoDB;

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_asset_claim()
SQL SECURITY INVOKER
BEGIN
  DECLARE eid VARCHAR(80);
  DECLARE reply JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT event_id INTO eid FROM asset_outbox
    WHERE state='READY' AND due_at<=CURRENT_TIMESTAMP(6)
    ORDER BY due_at,event_id LIMIT 1 FOR UPDATE SKIP LOCKED;
  IF eid IS NOT NULL THEN
    UPDATE asset_outbox SET claim_epoch=claim_epoch+1,attempts=attempts+1,
      due_at=TIMESTAMPADD(SECOND,15,CURRENT_TIMESTAMP(6)) WHERE event_id=eid;
    SELECT JSON_OBJECT('epoch',claim_epoch,'attempt',attempts,'destination',destination,
        'body',CAST(JSON_OBJECT('id',event_id,'type',event_type,'who',character_id,
        'source',IF(destination='PLAYER','world','player'),
        'op',operation_id,'version',aggregate_version,'schema',1,'time',
        CAST(UNIX_TIMESTAMP(committed_at)*1000 AS UNSIGNED),'payload',payload) AS CHAR))
      INTO reply FROM asset_outbox WHERE event_id=eid;
  END IF;
  COMMIT;
  SELECT IFNULL(reply,'null');
END//

-- 校验来源域已提交的原事件。消费者在业务事务之前确认内容与来源完全匹配。
CREATE PROCEDURE IF NOT EXISTS pop_asset_verify(IN evt JSON)
SQL SECURITY INVOKER
BEGIN
  SELECT EXISTS(SELECT 1 FROM asset_outbox WHERE event_id=evt->>'$.id'
      AND operation_id=evt->>'$.op' AND character_id=evt->>'$.who'
      AND event_type=evt->>'$.type' AND aggregate_version=evt->>'$.version'
      AND CAST(UNIX_TIMESTAMP(committed_at)*1000 AS UNSIGNED)=evt->>'$.time'
      AND evt->>'$.source'=IF(destination='PLAYER','world','player')
      AND evt->>'$.schema'=1 AND payload=evt->'$.payload');
END//

CREATE PROCEDURE IF NOT EXISTS pop_asset_delivery(IN eid VARCHAR(80),
    IN epoch_value BIGINT UNSIGNED, IN confirmed BOOLEAN)
SQL SECURITY INVOKER
BEGIN
  UPDATE asset_outbox SET state=IF(confirmed,'SENT',IF(attempts>=8,'QUARANTINED','READY')),
    due_at=TIMESTAMPADD(MICROSECOND,(25000+RAND()*25000)*POW(2,LEAST(attempts,8)),
                        CURRENT_TIMESTAMP(6))
    WHERE event_id=eid AND claim_epoch=epoch_value AND state='READY';
  SELECT ROW_COUNT();
END//

-- 运维修复失败依赖后请求重新发布原事件。旧的认领代次随重放一起失效。
CREATE PROCEDURE IF NOT EXISTS pop_asset_replay(IN eid VARCHAR(80))
SQL SECURITY INVOKER
BEGIN
  UPDATE asset_outbox SET state='READY',attempts=0,claim_epoch=claim_epoch+1,
    due_at=CURRENT_TIMESTAMP(6) WHERE event_id=eid AND state IN ('QUARANTINED','SENT');
  SELECT ROW_COUNT();
END//
DELIMITER ;

-- 按目的域观测待完成的事件、载荷体积与最早提交年龄。
CREATE OR REPLACE VIEW asset_delivery_backlog AS
  SELECT destination,state,COUNT(*) AS events,
    SUM(JSON_STORAGE_SIZE(payload)) AS payload_bytes,
    TIMESTAMPDIFF(SECOND,MIN(committed_at),CURRENT_TIMESTAMP(6)) AS oldest_age_seconds
  FROM asset_outbox WHERE state<>'SENT' GROUP BY destination,state;
