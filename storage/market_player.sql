-- 在每个已安装角色资产的主写库安装市场托管、接收容量、业务流水与待办收件箱。
SOURCE storage/market_events.sql
CREATE TABLE IF NOT EXISTS market_item_instance (
  instance_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  character_id BIGINT UNSIGNED NOT NULL, item_id BIGINT UNSIGNED NOT NULL,
  attributes JSON NOT NULL, locked_by CHAR(32) CHARACTER SET ascii COLLATE ascii_bin,
  CHECK(JSON_STORAGE_SIZE(attributes)<=2048),
  FOREIGN KEY(character_id) REFERENCES player_character(character_id)
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS market_reservation (
  trade CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  actor BIGINT UNSIGNED NOT NULL, custody CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  state ENUM('RESERVED','REJECTED','COMMITTED','RELEASED') NOT NULL,
  attributes JSON, PRIMARY KEY(trade,actor)
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS market_asset_ledger (
  trade CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  actor BIGINT UNSIGNED NOT NULL, stage ENUM('PREPARE','COMMIT','ABORT') NOT NULL,
  kind ENUM('CURRENCY','ITEM','INSTANCE') NOT NULL, asset BIGINT UNSIGNED NOT NULL,
  custody CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  delta DECIMAL(20,0) NOT NULL, quantity_after BIGINT UNSIGNED NOT NULL,
  version BIGINT UNSIGNED NOT NULL, PRIMARY KEY(trade,actor,stage,kind,asset)
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS market_pending (
  event_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  actor BIGINT UNSIGNED NOT NULL, body JSON NOT NULL, done BOOLEAN NOT NULL DEFAULT FALSE,
  owner_instance VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin,
  owner_epoch BIGINT UNSIGNED, KEY market_owner_jobs(actor,done)
) ENGINE=InnoDB;

DELIMITER //
-- 投递可由同桶任意消费者暂存，只有持有该角色写权的 Worker 完成后才确认。
CREATE PROCEDURE IF NOT EXISTS pop_market_stage(IN msg JSON)
SQL SECURITY INVOKER
BEGIN
  INSERT INTO market_pending(event_id,actor,body)
    VALUES(msg->>'$.id',msg->>'$.who',msg) ON DUPLICATE KEY UPDATE event_id=market_pending.event_id;
  SELECT done FROM market_pending WHERE event_id=msg->>'$.id' AND body=msg;
END//

-- 预留可用资源及接收或归还的容量。本地绝对结果受角色守卫和业务流水共同保护。
CREATE PROCEDURE IF NOT EXISTS pop_market_apply(IN evt JSON,IN version_value BIGINT UNSIGNED)
SQL SECURITY INVOKER
apply_work: BEGIN
  DECLARE tid,custody_key CHAR(32);
  DECLARE who,seller_id,buyer_id,goods,qty,money,cost BIGINT UNSIGNED;
  DECLARE out_key,in_key,out_qty,in_qty,before_out,before_in BIGINT UNSIGNED DEFAULT 0;
  DECLARE remaining_qty BIGINT UNSIGNED;
  DECLARE st,phase_name,out_kind,in_kind,result_code VARCHAR(16);
  DECLARE room DECIMAL(65,0) DEFAULT 0;
  DECLARE attrs JSON;
  DECLARE is_instance,valid_entry BOOLEAN DEFAULT FALSE;
  DECLARE eid VARCHAR(96);
  SET tid=evt->>'$.trade',who=evt->>'$.who',phase_name=evt->>'$.stage',
      seller_id=evt->>'$.seller',buyer_id=evt->>'$.buyer',goods=evt->>'$.item',
      qty=evt->>'$.quantity',money=evt->>'$.currency',cost=evt->>'$.price',
      custody_key=evt->>'$.custody',is_instance=evt->>'$.individual'=1;
  IF who=seller_id THEN
    SET out_key=goods,out_qty=qty,out_kind=IF(is_instance,'INSTANCE','ITEM'),
        in_key=money,in_qty=cost,in_kind='CURRENCY';
  ELSE
    SET in_key=goods,in_qty=qty,in_kind=IF(is_instance,'INSTANCE','ITEM'),
        out_key=money,out_qty=cost,out_kind='CURRENCY';
  END IF;
  SELECT state,attributes INTO st,attrs FROM market_reservation
    WHERE trade=tid AND actor=who FOR UPDATE;
  IF phase_name='PREPARE' AND st IS NULL THEN
    IF out_kind='INSTANCE' THEN
      SELECT attributes,1 INTO attrs,before_out FROM market_item_instance
        WHERE instance_id=custody_key AND character_id=who AND item_id=goods
          AND locked_by IS NULL FOR UPDATE;
    ELSE
      SELECT quantity INTO before_out FROM asset_balance WHERE character_id=who
        AND asset_kind=out_kind AND asset_id=out_key FOR UPDATE;
    END IF;
    SET valid_entry=before_out>=out_qty;
    IF in_kind='INSTANCE' THEN
      IF EXISTS(SELECT 1 FROM market_item_instance WHERE instance_id=custody_key
          AND NOT(character_id=seller_id AND locked_by<=>tid)) THEN SET valid_entry=FALSE; END IF;
    ELSE
      SELECT quantity INTO before_in FROM asset_balance WHERE character_id=who
        AND asset_kind=in_kind AND asset_id=in_key FOR UPDATE;
      CALL pop_asset_capacity(who,in_kind,in_key,room);
      IF before_in+room+in_qty>18446744073709551615 THEN SET valid_entry=FALSE; END IF;
    END IF;
    SET st=IF(valid_entry,'RESERVED','REJECTED');
    INSERT INTO market_reservation VALUES(tid,who,custody_key,st,attrs);
    IF valid_entry THEN
      SET remaining_qty=before_out-out_qty;
      IF out_kind='INSTANCE' THEN
        UPDATE market_item_instance SET locked_by=tid WHERE instance_id=custody_key;
      ELSE
        UPDATE asset_balance SET quantity=remaining_qty WHERE character_id=who
          AND asset_kind=out_kind AND asset_id=out_key;
        INSERT INTO asset_capacity_reservation VALUES(tid,who,out_kind,out_key,out_qty);
      END IF;
      IF in_kind<>'INSTANCE' THEN INSERT INTO asset_capacity_reservation VALUES(tid,who,in_kind,in_key,in_qty); END IF;
      INSERT INTO market_asset_ledger VALUES(tid,who,'PREPARE',out_kind,out_key,custody_key,
        -CAST(out_qty AS DECIMAL(20,0)),remaining_qty,version_value);
      UPDATE player_owner_guard SET asset_version=version_value WHERE character_id=who;
    END IF;
  ELSEIF phase_name='ABORT' AND (st IS NULL OR st='REJECTED') THEN
    SET st='RELEASED';
    INSERT INTO market_reservation VALUES(tid,who,custody_key,st,NULL)
      ON DUPLICATE KEY UPDATE state='RELEASED';
  ELSEIF phase_name IN ('ABORT','COMMIT') AND st='RESERVED' THEN
    DELETE FROM asset_capacity_reservation WHERE trade=tid AND actor=who;
    IF phase_name='ABORT' THEN
      SET in_kind=out_kind,in_key=out_key,in_qty=out_qty;
    ELSEIF out_kind='INSTANCE' THEN
      DELETE FROM market_item_instance WHERE instance_id=custody_key AND locked_by=tid;
    END IF;
    IF in_kind='INSTANCE' THEN
      IF phase_name='ABORT' THEN
        UPDATE market_item_instance SET locked_by=NULL WHERE instance_id=custody_key AND locked_by=tid;
      ELSE
        INSERT INTO market_item_instance VALUES(custody_key,who,goods,evt->'$.attributes',NULL);
      END IF;
      SET remaining_qty=1;
    ELSE
      SET before_in=0;
      SELECT quantity INTO before_in FROM asset_balance WHERE character_id=who
        AND asset_kind=in_kind AND asset_id=in_key FOR UPDATE;
      SET remaining_qty=before_in+in_qty;
      INSERT INTO asset_balance VALUES(who,in_kind,in_key,remaining_qty)
        ON DUPLICATE KEY UPDATE quantity=remaining_qty;
    END IF;
    SET st=IF(phase_name='ABORT','RELEASED','COMMITTED');
    UPDATE market_reservation SET state=st WHERE trade=tid AND actor=who;
    INSERT INTO market_asset_ledger VALUES(tid,who,phase_name,in_kind,in_key,
      custody_key,in_qty,remaining_qty,version_value);
    UPDATE player_owner_guard SET asset_version=version_value WHERE character_id=who;
  END IF;
  IF st IS NULL OR (phase_name='COMMIT' AND st<>'COMMITTED') OR
      (phase_name='ABORT' AND st<>'RELEASED') THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='missing market reservation'; END IF;
  SET result_code=IF(phase_name='PREPARE' AND st='RELEASED','REJECTED',st),
      eid=CONCAT(tid,':',who,':',phase_name,':reply');
  INSERT INTO market_outbox(event_id,recipient,body) VALUES(eid,who,
    JSON_OBJECT('id',eid,'trade',tid,'who',who,'stage',phase_name,'outcome',result_code,
      'attributes',attrs,'receipt_key',evt->>'$.receipt_key')) ON DUPLICATE KEY UPDATE event_id=eid;
  UPDATE market_pending SET done=TRUE WHERE event_id=evt->>'$.id';
END//
DELIMITER ;

DELIMITER //
-- 同桶最终决定在一个事务结算两个参与者。各自 Worker 先按持有者和代次授权，
-- 执行者按角色号升序锁两份守卫并复核授权，变更写权后由新 owner 重新授权。
CREATE PROCEDURE IF NOT EXISTS pop_market_process(IN instance_key VARCHAR(96), IN shard_count INT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE eid,other_eid VARCHAR(96);
  DECLARE who,other_id,s,b,first_key,second_key BIGINT UNSIGNED;
  DECLARE epoch1,epoch2,ver1,ver2 BIGINT UNSIGNED;
  DECLARE owner1,owner2 VARCHAR(96);
  DECLARE evt,other_evt JSON; DECLARE phase_name VARCHAR(12);
  DECLARE paired BOOLEAN DEFAULT FALSE; DECLARE progress_count INT DEFAULT 0;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET TRANSACTION ISOLATION LEVEL READ COMMITTED;
  START TRANSACTION;
  action: BEGIN
    SELECT p.event_id,g.player_owner_epoch INTO eid,epoch1 FROM market_pending p
      JOIN player_owner_guard g ON g.character_id=p.actor
      WHERE NOT p.done AND g.active AND g.owner_instance_id=instance_key
        AND NOT(p.owner_instance<=>instance_key AND p.owner_epoch<=>g.player_owner_epoch)
      ORDER BY p.event_id LIMIT 1;
    IF eid IS NOT NULL THEN
      UPDATE market_pending SET owner_instance=instance_key,owner_epoch=epoch1
        WHERE event_id=eid AND NOT done;
      SET progress_count=1; LEAVE action;
    END IF;
    SELECT p.event_id,p.body INTO eid,evt FROM market_pending p
      JOIN player_owner_guard g ON g.character_id=p.actor
      WHERE NOT p.done AND g.active AND g.owner_instance_id=instance_key
        AND p.owner_instance=g.owner_instance_id AND p.owner_epoch=g.player_owner_epoch
        AND (p.body->>'$.stage'='PREPARE' OR CAST(p.body->>'$.buyer' AS UNSIGNED)=0
          OR MOD(CAST(p.body->>'$.seller' AS UNSIGNED),shard_count)<>
             MOD(CAST(p.body->>'$.buyer' AS UNSIGNED),shard_count)
          OR EXISTS(SELECT 1 FROM market_pending q JOIN player_owner_guard h ON h.character_id=q.actor
            WHERE q.event_id=CONCAT(p.body->>'$.trade',':',
              IF(p.actor=CAST(p.body->>'$.seller' AS UNSIGNED),p.body->>'$.buyer',p.body->>'$.seller'),
              ':',p.body->>'$.stage') AND NOT q.done AND h.active
              AND q.owner_instance=h.owner_instance_id AND q.owner_epoch=h.player_owner_epoch))
      ORDER BY p.event_id LIMIT 1;
    IF eid IS NULL THEN LEAVE action; END IF;
    SET who=evt->>'$.who',s=evt->>'$.seller',b=evt->>'$.buyer',phase_name=evt->>'$.stage',
      paired=(phase_name<>'PREPARE' AND b>0 AND MOD(s,shard_count)=MOD(b,shard_count)),
      first_key=IF(paired,LEAST(s,b),who),second_key=GREATEST(s,b);
    SELECT owner_instance_id,player_owner_epoch,asset_version INTO owner1,epoch1,ver1
      FROM player_owner_guard WHERE character_id=first_key AND active FOR UPDATE;
    IF paired THEN
      SELECT owner_instance_id,player_owner_epoch,asset_version INTO owner2,epoch2,ver2
        FROM player_owner_guard WHERE character_id=second_key AND active FOR UPDATE;
    END IF;
    IF NOT EXISTS(SELECT 1 FROM market_pending WHERE event_id=eid AND NOT done
        AND owner_instance=instance_key AND owner_instance=IF(who=first_key,owner1,owner2)
        AND owner_epoch=IF(who=first_key,epoch1,epoch2) FOR UPDATE) THEN LEAVE action; END IF;
    IF paired THEN
      SET other_id=IF(who=s,b,s),other_eid=CONCAT(evt->>'$.trade',':',other_id,':',phase_name);
      SELECT body INTO other_evt FROM market_pending WHERE event_id=other_eid AND NOT done
        AND owner_instance=IF(other_id=first_key,owner1,owner2)
        AND owner_epoch=IF(other_id=first_key,epoch1,epoch2) FOR UPDATE;
      IF other_evt IS NULL THEN LEAVE action; END IF;
      IF who=s THEN
        CALL pop_market_apply(evt,IF(s=first_key,ver1,ver2)+1);
        CALL pop_market_apply(other_evt,IF(b=first_key,ver1,ver2)+1);
      ELSE
        CALL pop_market_apply(other_evt,IF(s=first_key,ver1,ver2)+1);
        CALL pop_market_apply(evt,IF(b=first_key,ver1,ver2)+1);
      END IF;
    ELSE
      CALL pop_market_apply(evt,ver1+1);
    END IF;
    SET progress_count=1;
  END;
  COMMIT;
  SELECT progress_count;
END//
DELIMITER ;
