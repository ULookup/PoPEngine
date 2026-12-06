-- 安装到每个角色分片，附件授权、资产流水和领取回执与角色资产共用一次事务。
SOURCE storage/season_events.sql

CREATE TABLE IF NOT EXISTS season_grant (
  character_id BIGINT UNSIGNED NOT NULL,
  grant_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  receipt_key CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  state ENUM('ready','revoked','claimed') NOT NULL,
  asset_kind ENUM('ITEM','CURRENCY') NULL,asset_id BIGINT UNSIGNED NULL,
  quantity BIGINT UNSIGNED NULL,expires_at BIGINT UNSIGNED NULL,
  request_id BIGINT UNSIGNED NULL,
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NULL UNIQUE,
  balance_after BIGINT UNSIGNED NULL,
  PRIMARY KEY(character_id,grant_id), UNIQUE(character_id,request_id)
) ENGINE=InnoDB;
DELIMITER //
-- 一条授权是一个终态不可逆的幂等记录。撤销缺失的授权会先建立墓碑。
CREATE PROCEDURE IF NOT EXISTS pop_season_grant(IN evt JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE gid CHAR(32);
  DECLARE receipt CHAR(64);
  DECLARE who,asset,qty,expires BIGINT UNSIGNED;
  DECLARE cmd,kind_value,progress VARCHAR(12);
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET gid=evt->>'$.id',who=evt->>'$.who',cmd=evt->>'$.kind',receipt=evt->>'$.receipt';
  IF who=0 OR NOT REGEXP_LIKE(gid,'^[a-f0-9]{32}$','c') OR cmd NOT IN ('install','revoke')
      OR receipt IS NULL OR NOT REGEXP_LIKE(receipt,'^[a-f0-9]{64}$','c') THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid_grant';
  END IF;
  START TRANSACTION;
  IF cmd='revoke' THEN
    INSERT INTO season_grant(character_id,grant_id,receipt_key,state) VALUES(who,gid,receipt,'revoked')
      ON DUPLICATE KEY UPDATE state=IF(state='claimed','claimed','revoked');
  ELSE
    SET kind_value=evt->>'$.asset_kind',asset=evt->>'$.asset',
      qty=evt->>'$.quantity',expires=evt->>'$.expires';
    IF asset IS NULL OR qty IS NULL OR expires IS NULL OR kind_value IS NULL OR
        asset=0 OR qty=0 OR expires=0 OR kind_value NOT IN ('ITEM','CURRENCY') THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid_attachment';
    END IF;
    INSERT INTO season_grant(character_id,grant_id,receipt_key,state,asset_kind,asset_id,quantity,expires_at)
      VALUES(who,gid,receipt,'ready',kind_value,asset,qty,expires)
      ON DUPLICATE KEY UPDATE grant_id=gid;
    IF EXISTS(SELECT 1 FROM season_grant WHERE character_id=who AND grant_id=gid
        AND asset_kind IS NOT NULL AND (asset_kind<>kind_value OR asset_id<>asset
        OR quantity<>qty OR expires_at<>expires)) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='grant_conflict';
    END IF;
  END IF;
  SELECT state INTO progress FROM season_grant WHERE character_id=who AND grant_id=gid AND receipt_key=receipt FOR UPDATE;
  IF progress IS NULL THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='grant_receipt_mismatch'; END IF;
  INSERT INTO season_event(event_id,character_id,kind,payload)
    VALUES(CONCAT(progress,':',gid),who,progress,JSON_OBJECT('kind',progress,'id',gid,'who',who,'receipt',receipt))
    ON DUPLICATE KEY UPDATE event_id=event_id;
  INSERT INTO season_inbox(event_id,character_id) VALUES(CONCAT(cmd,':',gid),who)
    ON DUPLICATE KEY UPDATE event_id=event_id;
  COMMIT;
  SELECT 'ok';
END//

-- 守卫、授权与资产在同一事务内锁定；重试沿用首次领取时的余额和操作号。
CREATE PROCEDURE IF NOT EXISTS pop_season_claim(IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED,
    IN sess BIGINT UNSIGNED, IN instance_key VARCHAR(96), IN epoch_value BIGINT UNSIGNED,
    IN req BIGINT UNSIGNED, IN gid CHAR(32), IN new_op CHAR(32))
SQL SECURITY INVOKER
BEGIN
  DECLARE code VARCHAR(16) DEFAULT 'missing';
  DECLARE owner_key VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE owner_epoch,ver,aid,qty,until_ts,before_qty,after_qty BIGINT UNSIGNED;
  DECLARE reserved_room DECIMAL(65,0);
  DECLARE progress,kind_value VARCHAR(16);
  DECLARE prior_gid,op CHAR(32);
  DECLARE receipt CHAR(64);
  DECLARE valid_session BOOLEAN DEFAULT FALSE;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  work: BEGIN
    SELECT owner_instance_id,player_owner_epoch,asset_version INTO owner_key,owner_epoch,ver
      FROM player_owner_guard WHERE character_id=who AND active FOR UPDATE;
    SELECT (account_id=acct AND session_epoch=sess AND (has_session OR EXISTS(
      SELECT 1 FROM player_selected_binding WHERE character_id=who AND session_epoch=sess)))
      INTO valid_session FROM player_character WHERE character_id=who FOR SHARE;
    IF NOT valid_session OR owner_key IS NULL OR owner_key<>instance_key OR owner_epoch<>epoch_value
      THEN SET code='stale'; LEAVE work; END IF;
    IF req=0 OR NOT REGEXP_LIKE(gid,'^[a-f0-9]{32}$','c') THEN
      SET code='rejected'; LEAVE work; END IF;
    SELECT grant_id INTO prior_gid FROM season_grant WHERE character_id=who AND request_id=req;
    IF prior_gid<>gid THEN SET code='conflict'; LEAVE work; END IF;
    SELECT state,asset_kind,asset_id,quantity,expires_at,operation_id,balance_after,receipt_key
      INTO progress,kind_value,aid,qty,until_ts,op,after_qty,receipt FROM season_grant
      WHERE character_id=who AND grant_id=gid FOR UPDATE;
    IF progress IS NULL THEN SET code='pending'; LEAVE work; END IF;
    IF progress IN ('claimed','revoked') THEN SET code=progress; LEAVE work; END IF;
    IF until_ts<=UNIX_TIMESTAMP() THEN SET code='expired'; LEAVE work; END IF;
    SET before_qty=0;
    SELECT quantity INTO before_qty FROM asset_balance
      WHERE character_id=who AND asset_kind=kind_value AND asset_id=aid FOR UPDATE;
    CALL pop_asset_capacity(who,kind_value,aid,reserved_room);
    IF CAST(before_qty AS DECIMAL(65,0))+qty+reserved_room>18446744073709551615 THEN
      SET code='rejected'; LEAVE work;
    END IF;
    SET after_qty=before_qty+qty,op=new_op,ver=ver+1;
    INSERT INTO asset_balance VALUES(who,kind_value,aid,after_qty)
      ON DUPLICATE KEY UPDATE quantity=after_qty;
    UPDATE player_owner_guard SET asset_version=ver WHERE character_id=who;
    INSERT INTO asset_ledger VALUES(op,'REWARD',who,kind_value,aid,ver,before_qty,qty,after_qty);
    UPDATE season_grant SET state='claimed',request_id=req,operation_id=op,balance_after=after_qty
      WHERE character_id=who AND grant_id=gid;
    INSERT INTO season_event(event_id,character_id,kind,payload) VALUES(CONCAT('claimed:',gid),
      who,'claimed',JSON_OBJECT('kind','claimed','id',gid,'who',who,'receipt',receipt));
    SET code='claimed';
  END;
  COMMIT;
  SELECT JSON_OBJECT('status',code,'op',IFNULL(op,''),'balance',IFNULL(after_qty,0));
END//
DELIMITER ;
