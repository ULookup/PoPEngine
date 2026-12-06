-- 安装角色分片的资产守卫、游戏商品、余额、请求结果、流水及可靠收发记录。
SOURCE storage/asset_events.sql

CREATE TABLE IF NOT EXISTS player_owner_guard (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  owner_instance_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  player_owner_epoch BIGINT UNSIGNED NOT NULL,
  active BOOLEAN NOT NULL DEFAULT TRUE,
  asset_version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  FOREIGN KEY(character_id) REFERENCES player_character(character_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS asset_product (
  product_id BIGINT UNSIGNED PRIMARY KEY,
  currency_id BIGINT UNSIGNED NOT NULL,
  unit_price BIGINT UNSIGNED NOT NULL,
  item_id BIGINT UNSIGNED NOT NULL,
  units_per_purchase BIGINT UNSIGNED NOT NULL,
  enabled BOOLEAN NOT NULL DEFAULT TRUE,
  CHECK(currency_id>0 AND item_id>0 AND units_per_purchase>0)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS asset_balance (
  character_id BIGINT UNSIGNED NOT NULL,
  asset_kind ENUM('CURRENCY','ITEM') NOT NULL,
  asset_id BIGINT UNSIGNED NOT NULL,
  quantity BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(character_id,asset_kind,asset_id),
  FOREIGN KEY(character_id) REFERENCES player_character(character_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS asset_capacity_reservation (
  trade CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  actor BIGINT UNSIGNED NOT NULL, kind ENUM('CURRENCY','ITEM') NOT NULL,
  asset BIGINT UNSIGNED NOT NULL, amount BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(trade,actor,kind,asset), KEY capacity_by_asset(actor,kind,asset)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS asset_operation (
  character_id BIGINT UNSIGNED NOT NULL, request_id BIGINT UNSIGNED NOT NULL,
  operation_type ENUM('BUY','USE') NOT NULL,
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  product_id BIGINT UNSIGNED NOT NULL, quantity BIGINT UNSIGNED NOT NULL,
  space_id BIGINT UNSIGNED NOT NULL, entity_generation BIGINT UNSIGNED NOT NULL,
  result ENUM('committed','rejected') NOT NULL, reason VARCHAR(48) NOT NULL,
  balance_after BIGINT UNSIGNED NOT NULL, items_after BIGINT UNSIGNED NOT NULL,
  use_state ENUM('NONE','DEDUCTED','APPLIED','REFUNDED') NOT NULL DEFAULT 'NONE',
  PRIMARY KEY(character_id,request_id), KEY reserved_refunds(character_id,product_id,use_state)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS asset_ledger (
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  effect_kind ENUM('BUY','USE','REFUND','REWARD') NOT NULL,
  character_id BIGINT UNSIGNED NOT NULL, asset_kind ENUM('CURRENCY','ITEM') NOT NULL,
  asset_id BIGINT UNSIGNED NOT NULL, version BIGINT UNSIGNED NOT NULL,
  quantity_before BIGINT UNSIGNED NOT NULL, delta DECIMAL(20,0) NOT NULL,
  quantity_after BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(operation_id,effect_kind,asset_kind,asset_id),
  KEY asset_history(character_id,version)
) ENGINE=InnoDB;

-- 接收先于 owner 上线的事件；只有当前 owner 可以在同一事务写 Inbox 与资产。
CREATE TABLE IF NOT EXISTS asset_delivery_pending (
  event_id VARCHAR(80) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  character_id BIGINT UNSIGNED NOT NULL, envelope JSON NOT NULL,
  attempts INT UNSIGNED NOT NULL DEFAULT 0,
  state ENUM('READY','QUARANTINED') NOT NULL DEFAULT 'READY',
  due_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
  KEY pending_recipient(character_id,state,due_at)
) ENGINE=InnoDB;

DELIMITER //
-- 汇总该角色本资产的市场占位。调用方已持有角色守卫，退款占位在扣除流水中登记。
CREATE PROCEDURE IF NOT EXISTS pop_asset_capacity(IN who BIGINT UNSIGNED,IN k VARCHAR(12),
    IN a BIGINT UNSIGNED,OUT held DECIMAL(65,0))
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SELECT COALESCE(SUM(amount),0) INTO held FROM asset_capacity_reservation
    WHERE actor=who AND kind=k AND asset=a;
  IF k='ITEM' THEN
    SELECT held+COALESCE(SUM(quantity),0) INTO held FROM asset_operation
      WHERE character_id=who AND product_id=a AND use_state='DEDUCTED';
  END IF;
END//


DROP PROCEDURE IF EXISTS pop_asset_owner//
CREATE PROCEDURE pop_asset_owner(IN acct BIGINT UNSIGNED,
    IN who BIGINT UNSIGNED, IN sess BIGINT UNSIGNED, IN instance_key VARCHAR(96))
SQL SECURITY INVOKER
BEGIN
  DECLARE curr VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE epoch_value BIGINT UNSIGNED DEFAULT 0;
  DECLARE ok BOOLEAN DEFAULT FALSE;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT owner_instance_id INTO curr FROM player_owner_guard WHERE character_id=who FOR UPDATE;
  SELECT (account_id=acct AND session_epoch=sess AND (has_session OR EXISTS (
    SELECT 1 FROM player_selected_binding WHERE character_id=who AND session_epoch=sess))) INTO ok
    FROM player_character WHERE character_id=who FOR SHARE;
  IF ok AND sess>0 AND LENGTH(instance_key)>0 AND curr IS NULL THEN
    INSERT INTO player_owner_guard(character_id,owner_instance_id,player_owner_epoch)
      VALUES(who,instance_key,1) ON DUPLICATE KEY UPDATE character_id=who;
  END IF;
  IF ok THEN
    SELECT player_owner_epoch INTO epoch_value FROM player_owner_guard
      WHERE character_id=who AND owner_instance_id=instance_key AND active;
  END IF;
  COMMIT;
  SELECT epoch_value;
END//

-- 本过程管理事务。旧 owner、旧会话和命令冲突不会带来资产副作用。
DROP PROCEDURE IF EXISTS pop_asset_operation//
CREATE PROCEDURE pop_asset_operation(IN command_kind VARCHAR(12),
    IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN sess BIGINT UNSIGNED,
    IN rid BIGINT UNSIGNED, IN product BIGINT UNSIGNED, IN amount BIGINT UNSIGNED,
    IN target_space BIGINT UNSIGNED, IN generation BIGINT UNSIGNED,
    IN instance_key VARCHAR(96), IN epoch_value BIGINT UNSIGNED, IN candidate_id CHAR(32))
SQL SECURITY INVOKER
BEGIN
  DECLARE current_epoch, version_value BIGINT UNSIGNED;
  DECLARE current_instance VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE current_session BOOLEAN DEFAULT FALSE;
  DECLARE original_id CHAR(32);
  DECLARE operation_kind VARCHAR(8);
  DECLARE progress_state VARCHAR(16) DEFAULT 'NONE';
  DECLARE money_key,item_key,price,item_units BIGINT UNSIGNED;
  DECLARE funds,items,balance_result,items_result BIGINT UNSIGNED DEFAULT 0;
  DECLARE pay,take_items,holds DECIMAL(65,0) DEFAULT 0;
  DECLARE code VARCHAR(16) DEFAULT 'rejected';
  DECLARE why VARCHAR(48) DEFAULT '';
  DECLARE event_kind VARCHAR(32);
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET operation_kind=IF(command_kind IN ('BUY','QUERY_BUY'),'BUY','USE');
  START TRANSACTION;
  work: BEGIN
    SELECT owner_instance_id,player_owner_epoch,asset_version
      INTO current_instance,current_epoch,version_value FROM player_owner_guard
      WHERE character_id=who AND active FOR UPDATE;
    SELECT (account_id=acct AND session_epoch=sess AND has_session) INTO current_session
      FROM player_character WHERE character_id=who FOR SHARE;
    IF current_epoch IS NULL OR current_epoch<>epoch_value OR current_instance<>instance_key
       OR NOT current_session THEN SET code='stale'; LEAVE work; END IF;
    SELECT operation_id,result,reason,balance_after,items_after,use_state INTO
      original_id,code,why,balance_result,items_result,progress_state FROM asset_operation
      WHERE character_id=who AND request_id=rid;
    IF original_id IS NOT NULL THEN
      IF NOT EXISTS(SELECT 1 FROM asset_operation WHERE character_id=who AND request_id=rid
        AND operation_type=operation_kind AND (command_kind IN ('QUERY_BUY','QUERY_USE')
          OR (product_id=product AND quantity=amount AND space_id=target_space
              AND entity_generation=generation))) THEN
        SET code='conflict',why='request_parameters_changed',original_id=NULL,
          balance_result=0,items_result=0;
      END IF;
      LEAVE work;
    END IF;
    IF command_kind IN ('QUERY_BUY','QUERY_USE') THEN SET code='not_found'; LEAVE work; END IF;
    IF rid=0 OR amount=0 OR product=0 OR command_kind NOT IN ('BUY','USE')
       OR (command_kind='USE' AND (target_space=0 OR generation=0)) THEN
      SET code='rejected',why='invalid_operation'; LEAVE work;
    END IF;
    SET original_id=candidate_id;
    change_assets: BEGIN
      IF command_kind='BUY' THEN
        SELECT currency_id,unit_price,item_id,units_per_purchase INTO money_key,price,item_key,item_units
          FROM asset_product WHERE product_id=product AND enabled FOR SHARE;
        IF money_key IS NULL THEN SET why='unavailable_product'; LEAVE change_assets; END IF;
        SET pay=CAST(amount AS DECIMAL(65,0))*price,
            take_items=CAST(amount AS DECIMAL(65,0))*item_units;
        SELECT quantity INTO funds FROM asset_balance
          WHERE character_id=who AND asset_kind='CURRENCY' AND asset_id=money_key FOR UPDATE;
        IF funds<pay THEN SET why='insufficient_currency'; LEAVE change_assets; END IF;
      ELSE
        SET item_key=product,take_items=amount;
      END IF;
      SELECT quantity INTO items FROM asset_balance
        WHERE character_id=who AND asset_kind='ITEM' AND asset_id=item_key FOR UPDATE;
      IF command_kind='BUY' THEN
        CALL pop_asset_capacity(who,'ITEM',item_key,holds);
      END IF;
      IF command_kind='BUY' AND take_items+items+holds>18446744073709551615 THEN
        SET why='capacity_exceeded'; LEAVE change_assets;
      ELSEIF command_kind='USE' AND items<take_items THEN
        SET why='insufficient_items'; LEAVE change_assets;
      END IF;
      SET version_value=version_value+1;
      IF command_kind='BUY' THEN
        SET balance_result=funds-pay,items_result=items+take_items;
        UPDATE asset_balance SET quantity=balance_result WHERE character_id=who
          AND asset_kind='CURRENCY' AND asset_id=money_key;
        INSERT INTO asset_ledger VALUES(original_id,'BUY',who,'CURRENCY',
          money_key,version_value,funds,-pay,balance_result);
      ELSE
        SET items_result=items-take_items;
      END IF;
      INSERT INTO asset_balance VALUES(who,'ITEM',item_key,items_result)
        ON DUPLICATE KEY UPDATE quantity=items_result;
      INSERT INTO asset_ledger VALUES(original_id,operation_kind,who,'ITEM',item_key,
        version_value,items,CAST(items_result AS DECIMAL(65,0))-items,items_result);
      UPDATE player_owner_guard SET asset_version=version_value WHERE character_id=who;
      SET code='committed',event_kind=IF(command_kind='BUY','purchased','use_deducted');
      INSERT INTO asset_outbox(event_id,event_type,destination,character_id,operation_id,
        aggregate_version,payload) VALUES(CONCAT(event_kind,':',original_id),event_kind,
        IF(command_kind='BUY','AUDIT','WORLD'),who,original_id,version_value,
        JSON_OBJECT('item',item_key,'quantity',take_items,'space',target_space,'generation',generation));
    END;
    INSERT INTO asset_operation VALUES(who,rid,operation_kind,original_id,product,amount,
      target_space,generation,code,why,balance_result,items_result,
      IF(command_kind='USE' AND code='committed','DEDUCTED','NONE'));
  END;
  COMMIT;
  SELECT JSON_OBJECT('code',code,'op',IFNULL(original_id,''),'balance',balance_result,
                     'count',items_result,'reason',why,'progress',
                     IF(operation_kind='USE' AND code='committed',
                        IF(command_kind='QUERY_USE',progress_state,'DEDUCTED'),'NONE'));
END//
DELIMITER ;

DELIMITER //
-- 把可信订阅收到的事件交给当前角色 owner。重复消息只在资产事务完成后获得确认。
CREATE PROCEDURE IF NOT EXISTS pop_asset_stage(IN envelope_value JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE eid VARCHAR(80); DECLARE who BIGINT UNSIGNED;
  DECLARE done BOOLEAN DEFAULT FALSE;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET eid=envelope_value->>'$.id',who=envelope_value->>'$.who';
  START TRANSACTION;
  IF EXISTS(SELECT 1 FROM asset_inbox WHERE event_id=eid) THEN SET done=TRUE;
  ELSE
    INSERT INTO asset_delivery_pending(event_id,character_id,envelope)
      VALUES(eid,who,envelope_value)
      ON DUPLICATE KEY UPDATE event_id=eid;
    IF NOT EXISTS(SELECT 1 FROM asset_delivery_pending WHERE event_id=eid
        AND character_id=who AND envelope=envelope_value) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='event body conflict';
    END IF;
  END IF;
  COMMIT;
  SELECT CAST(done AS UNSIGNED);
END//

-- Tick 以外的 Player 资产执行器按实际持有的写权处理一个待投递事件。
DROP PROCEDURE IF EXISTS pop_asset_apply_one//
CREATE PROCEDURE pop_asset_apply_one(IN instance_key VARCHAR(96))
SQL SECURITY INVOKER
BEGIN
  DECLARE eid VARCHAR(80); DECLARE who,epoch_value,version_value,ikey,amount BIGINT UNSIGNED;
  DECLARE before_value,after_value BIGINT UNSIGNED DEFAULT 0;
  DECLARE holds DECIMAL(65,0) DEFAULT 0;
  DECLARE evt JSON; DECLARE stable_id CHAR(32); DECLARE kind VARCHAR(32);
  DECLARE decision VARCHAR(16); DECLARE local_state VARCHAR(16); DECLARE observed VARCHAR(96);
  DECLARE processed INT DEFAULT 0;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION
  BEGIN
    ROLLBACK;
    IF eid IS NULL THEN RESIGNAL; END IF;
    UPDATE asset_delivery_pending p JOIN player_owner_guard g ON g.character_id=p.character_id
      SET p.attempts=p.attempts+1,p.state=IF(p.attempts>=7,'QUARANTINED','READY'),
          p.due_at=TIMESTAMPADD(MICROSECOND,50000*POW(2,LEAST(p.attempts,8)),CURRENT_TIMESTAMP(6))
      WHERE p.event_id=eid AND g.owner_instance_id=instance_key AND g.player_owner_epoch=epoch_value;
    SELECT 0;
  END;
  START TRANSACTION;
  work: BEGIN
    SELECT p.event_id,p.character_id,g.player_owner_epoch INTO eid,who,epoch_value
      FROM asset_delivery_pending p JOIN player_owner_guard g ON g.character_id=p.character_id
      WHERE g.owner_instance_id=instance_key AND g.active AND p.state='READY'
        AND p.due_at<=CURRENT_TIMESTAMP(6) ORDER BY p.due_at,p.event_id LIMIT 1;
    IF eid IS NULL THEN LEAVE work; END IF;
    SELECT owner_instance_id,asset_version INTO observed,version_value FROM player_owner_guard
      WHERE character_id=who AND active AND player_owner_epoch=epoch_value FOR UPDATE;
    IF observed IS NULL OR observed<>instance_key THEN LEAVE work; END IF;
    SELECT envelope INTO evt FROM asset_delivery_pending WHERE event_id=eid FOR UPDATE;
    IF evt IS NULL THEN LEAVE work; END IF;
    IF EXISTS(SELECT 1 FROM asset_inbox WHERE event_id=eid) THEN
      DELETE FROM asset_delivery_pending WHERE event_id=eid; SET processed=1; LEAVE work;
    END IF;
    SET stable_id=evt->>'$.op',kind=evt->>'$.type',
        ikey=evt->>'$.payload.item',amount=evt->>'$.payload.quantity';
    IF kind NOT IN ('death_reward','use_cancelled','use_applied') OR ikey=0 OR amount=0 THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid asset event';
    END IF;
    IF kind<>'death_reward' THEN
      SELECT use_state INTO local_state FROM asset_operation WHERE operation_id=stable_id
        AND character_id=who AND operation_type='USE' AND result='committed'
        AND product_id=ikey AND quantity=amount AND space_id=evt->>'$.payload.space'
        AND entity_generation=evt->>'$.payload.generation' FOR UPDATE;
      SET decision=IF(kind='use_applied','APPLIED','REFUNDED');
      IF local_state IS NULL OR local_state NOT IN ('DEDUCTED',decision) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='effect decision conflict';
      END IF;
    END IF;
    IF kind='use_applied' THEN
      UPDATE asset_operation SET use_state='APPLIED' WHERE operation_id=stable_id;
    ELSEIF NOT EXISTS(SELECT 1 FROM asset_ledger WHERE operation_id=stable_id
        AND effect_kind=IF(kind='death_reward','REWARD','REFUND')) THEN
      SELECT quantity INTO before_value FROM asset_balance WHERE character_id=who
        AND asset_kind='ITEM' AND asset_id=ikey FOR UPDATE;
      -- 退款占位与余额同事务转换，其他资产域的容量校验只计算仍待兑现的占位。
      IF kind='use_cancelled' THEN
        UPDATE asset_operation SET use_state='REFUNDED' WHERE operation_id=stable_id;
      END IF;
      CALL pop_asset_capacity(who,'ITEM',ikey,holds);
      IF CAST(before_value AS DECIMAL(65,0))+amount+holds>18446744073709551615 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='item capacity exceeded';
      END IF;
      SET after_value=before_value+amount,version_value=version_value+1;
      INSERT INTO asset_balance VALUES(who,'ITEM',ikey,after_value)
        ON DUPLICATE KEY UPDATE quantity=after_value;
      INSERT INTO asset_ledger VALUES(stable_id,IF(kind='death_reward','REWARD','REFUND'),
        who,'ITEM',ikey,version_value,before_value,amount,after_value);
      UPDATE player_owner_guard SET asset_version=version_value WHERE character_id=who;
      INSERT INTO asset_outbox(event_id,event_type,destination,character_id,operation_id,
          aggregate_version,payload) VALUES(CONCAT('posted:',stable_id),'asset_posted','AUDIT',
          who,stable_id,version_value,JSON_OBJECT('item',ikey,'quantity',amount,'effect',kind));
    ELSEIF NOT EXISTS(SELECT 1 FROM asset_ledger WHERE operation_id=stable_id
          AND effect_kind=IF(kind='death_reward','REWARD','REFUND') AND character_id=who
          AND asset_kind='ITEM' AND asset_id=ikey AND delta=amount) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='business identity conflict';
    END IF;
    INSERT INTO asset_inbox(event_id,operation_id) VALUES(eid,stable_id);
    DELETE FROM asset_delivery_pending WHERE event_id=eid;
    SET processed=1;
  END;
  COMMIT;
  SELECT processed;
END//
DELIMITER ;

DELIMITER //
-- 原事件在处理预算耗尽后保留原文，恢复重放沿用同一业务号和已审计参数。
CREATE PROCEDURE IF NOT EXISTS pop_asset_retry_pending(IN eid VARCHAR(80))
SQL SECURITY INVOKER
BEGIN
  UPDATE asset_delivery_pending SET attempts=0,state='READY',due_at=CURRENT_TIMESTAMP(6)
    WHERE event_id=eid AND state='QUARANTINED';
  SELECT ROW_COUNT();
END//

-- 将已核实来源的购买或入账通知写入本桶的审计订阅水位。
CREATE PROCEDURE IF NOT EXISTS pop_asset_audit(IN eid VARCHAR(80), IN stable_id CHAR(32))
SQL SECURITY INVOKER
BEGIN
  INSERT INTO asset_inbox(event_id,operation_id) VALUES(eid,stable_id)
    ON DUPLICATE KEY UPDATE event_id=eid;
  SELECT 1;
END//
DELIMITER ;
