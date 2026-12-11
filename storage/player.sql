-- 安装角色分片的归属、会话水位和稳定请求记录。角色由游戏服在所属分片登记。
CREATE TABLE IF NOT EXISTS player_character (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  account_id BIGINT UNSIGNED NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL DEFAULT 0,
  has_session BOOLEAN NOT NULL DEFAULT FALSE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS player_owner_guard (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  owner_instance_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  player_owner_epoch BIGINT UNSIGNED NOT NULL,
  active BOOLEAN NOT NULL DEFAULT TRUE,
  asset_version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  INDEX(owner_instance_id,active,character_id),
  FOREIGN KEY(character_id) REFERENCES player_character(character_id)
) ENGINE=InnoDB;

SOURCE storage/procedures/player_transfer.sql

CREATE TABLE IF NOT EXISTS player_entry_request (
  character_id BIGINT UNSIGNED NOT NULL,
  request_id BIGINT UNSIGNED NOT NULL,
  space_id BIGINT UNSIGNED NOT NULL,
  connection_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  reconnect BOOLEAN NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL,
  state ENUM('PENDING','ACTIVE','REJECTED') NOT NULL,
  reason VARCHAR(96) NOT NULL DEFAULT '',
  PRIMARY KEY(character_id,request_id),
  UNIQUE(character_id,session_epoch),
  FOREIGN KEY(character_id) REFERENCES player_character(character_id)
) ENGINE=InnoDB;

-- 普通入场无需附加记录。匹配首次入场在同一角色事务中保存原组局号，供重试与恢复复核。
CREATE TABLE IF NOT EXISTS player_entry_match (
  character_id BIGINT UNSIGNED NOT NULL, request_id BIGINT UNSIGNED NOT NULL,
  match_id BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(character_id,request_id),
  FOREIGN KEY(character_id,request_id) REFERENCES player_entry_request(character_id,request_id)
) ENGINE=InnoDB;

-- 独立选角与入场共用角色会话代次。连接重试可找回原绑定，被替换的连接不能重新取得旧代次。
CREATE TABLE IF NOT EXISTS player_public_selection (
  character_id BIGINT UNSIGNED NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL,
  connection_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  request_id BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(character_id,session_epoch),
  UNIQUE(character_id,connection_id),
  FOREIGN KEY(character_id) REFERENCES player_character(character_id)
) ENGINE=InnoDB;

-- 一次首次入场尝试会推进角色代次。若仍是原选角连接，可在等待或被拒后继续公共业务。
CREATE OR REPLACE VIEW player_selected_binding AS
SELECT p.character_id,s.connection_id,s.session_epoch AS selected_epoch,p.session_epoch
FROM player_character p JOIN player_public_selection s ON s.character_id=p.character_id
WHERE s.session_epoch=(SELECT MAX(latest.session_epoch) FROM player_public_selection latest
  WHERE latest.character_id=p.character_id)
  AND (s.session_epoch=p.session_epoch OR EXISTS(SELECT 1 FROM player_entry_request e
    WHERE e.character_id=p.character_id AND e.session_epoch=p.session_epoch
    AND e.connection_id=s.connection_id AND e.state IN ('PENDING','REJECTED')));

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_select_character(
  IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN rid BIGINT UNSIGNED,
  IN conn CHAR(32) CHARACTER SET ascii COLLATE ascii_bin, IN worker_id VARCHAR(96))
SQL SECURITY INVOKER
BEGIN
  DECLARE owner_id, latest, prior_epoch, prior_request BIGINT UNSIGNED;
  DECLARE active_avatar BOOLEAN;
  DECLARE owner_worker VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE result_epoch,lease_row BIGINT UNSIGNED DEFAULT 0;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT shard_id INTO lease_row FROM control_guard WHERE shard_id=1 FOR SHARE;
  SELECT owner_instance_id INTO owner_worker FROM player_owner_guard WHERE character_id=who FOR SHARE;
  SELECT account_id,session_epoch,has_session INTO owner_id,latest,active_avatar
    FROM player_character WHERE character_id=who FOR UPDATE;
  IF ((owner_worker IS NULL AND NOT EXISTS(SELECT 1 FROM player_worker_drain WHERE instance_id=worker_id))
      OR owner_worker=worker_id) AND owner_id=acct AND rid>0 AND conn REGEXP '^[a-f0-9]{32}$' THEN
    SELECT session_epoch,request_id INTO prior_epoch,prior_request
      FROM player_public_selection WHERE character_id=who AND connection_id=conn;
    IF prior_epoch=latest AND prior_request=rid THEN
      SET result_epoch=latest;
    ELSEIF prior_epoch IS NULL AND NOT active_avatar AND NOT EXISTS (
      SELECT 1 FROM player_entry_request WHERE character_id=who
        AND session_epoch=latest AND state='PENDING') THEN
      SET result_epoch=latest+1;
      INSERT INTO player_public_selection VALUES(who,result_epoch,conn,rid);
      UPDATE player_character SET session_epoch=result_epoch WHERE character_id=who;
    END IF;
  END IF;
  IF result_epoch>0 AND owner_worker IS NULL THEN
    INSERT INTO player_owner_guard(character_id,owner_instance_id,player_owner_epoch) VALUES(who,worker_id,1);
  END IF;
  COMMIT;
  SELECT result_epoch;
END//

CREATE PROCEDURE IF NOT EXISTS pop_player_entry_v3(
  IN op VARCHAR(12), IN account_key BIGINT UNSIGNED,
  IN who BIGINT UNSIGNED, IN target BIGINT UNSIGNED,
  IN rid BIGINT UNSIGNED, IN conn CHAR(32) CHARACTER SET ascii COLLATE ascii_bin,
  IN reconnecting BOOLEAN, IN failure VARCHAR(96), IN match_key BIGINT UNSIGNED, IN worker_id VARCHAR(96))
SQL SECURITY INVOKER
proc: BEGIN
  DECLARE owner_id, latest, epoch_value,lease_row BIGINT UNSIGNED;
  DECLARE has_active BOOLEAN;
  DECLARE owner_worker VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE previous_state VARCHAR(12);
  DECLARE previous_conn CHAR(32) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE previous_id, previous_space, previous_match BIGINT UNSIGNED;
  DECLARE previous_reconnect BOOLEAN;
  DECLARE result_code VARCHAR(12) DEFAULT 'ready';
  DECLARE result_reason VARCHAR(96) DEFAULT '';
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  work: BEGIN
    SELECT shard_id INTO lease_row FROM control_guard WHERE shard_id=1 FOR SHARE;
    SELECT owner_instance_id INTO owner_worker FROM player_owner_guard WHERE character_id=who FOR SHARE;
    IF (owner_worker IS NOT NULL AND owner_worker<>worker_id) OR
       (owner_worker IS NULL AND EXISTS(SELECT 1 FROM player_worker_drain WHERE instance_id=worker_id)) THEN
      SET result_code='retry',result_reason='player_owner_changed'; LEAVE work;
    END IF;
    SELECT account_id, session_epoch, has_session INTO owner_id, latest, has_active
      FROM player_character WHERE character_id=who FOR UPDATE;
    IF owner_id IS NULL OR owner_id<>account_key THEN
      SET result_code='rejected',result_reason='character_forbidden';
      LEAVE work;
    END IF;

    SELECT session_epoch INTO epoch_value FROM player_entry_request
      WHERE character_id=who AND request_id=rid;
    IF epoch_value IS NOT NULL THEN
      IF NOT EXISTS (SELECT 1 FROM player_entry_request WHERE character_id=who
          AND request_id=rid AND connection_id=conn AND space_id=target
          AND reconnect=reconnecting) OR match_key<>IFNULL((
            SELECT match_id FROM player_entry_match WHERE character_id=who AND request_id=rid),0) THEN
        SET result_code='rejected',result_reason='request_conflict';
      ELSEIF epoch_value<>latest THEN
        SET result_code='rejected',result_reason='session_superseded';
      ELSE
        SELECT state,reason INTO previous_state,result_reason FROM player_entry_request
          WHERE character_id=who AND request_id=rid;
        IF previous_state='REJECTED' THEN
          SET result_code='rejected';
        ELSEIF op='finish' THEN
          UPDATE player_entry_request SET state='ACTIVE' WHERE character_id=who AND request_id=rid;
          UPDATE player_character SET has_session=TRUE WHERE character_id=who;
        ELSEIF op='cancel' THEN
          IF previous_state='ACTIVE' THEN
            SET result_code='retry',result_reason='query_active_session';
          ELSE
            UPDATE player_entry_request SET state='REJECTED',reason=failure
              WHERE character_id=who AND request_id=rid;
            SET result_code='rejected',result_reason=failure;
          END IF;
        END IF;
      END IF;
      LEAVE work;
    END IF;

    IF op<>'begin' THEN
      SET result_code='rejected',result_reason='unknown_request';
      LEAVE work;
    END IF;
    -- 独立选角绑定持有首次入场权，同角色的旧物理连接无法越过选角代次。
    IF NOT reconnecting AND EXISTS (SELECT 1 FROM player_public_selection s WHERE s.character_id=who
        AND s.session_epoch=(SELECT MAX(s2.session_epoch) FROM player_public_selection s2
          WHERE s2.character_id=who) AND s.connection_id<>conn) THEN
      SET result_code='rejected',result_reason='selection_superseded'; LEAVE work;
    END IF;
    SELECT state,connection_id,request_id,space_id,reconnect
      INTO previous_state,previous_conn,previous_id,previous_space,previous_reconnect
      FROM player_entry_request
      WHERE character_id=who AND session_epoch=latest;
    IF (has_active OR previous_state IN ('ACTIVE','PENDING')) AND NOT reconnecting THEN
      SET result_code='rejected',result_reason='already_entering';
      LEAVE work;
    END IF;
    IF reconnecting AND (latest=0 OR previous_conn=conn OR
        (NOT has_active AND IFNULL(previous_state,'')<>'PENDING')) THEN
      SET result_code='rejected',result_reason='new_connection_required';
      LEAVE work;
    END IF;
    IF previous_state='PENDING' THEN
      -- 连接已断开时，Player 仍可按原身份查明旧操作，再向新连接分配代次。
      SELECT match_id INTO previous_match FROM player_entry_match
        WHERE character_id=who AND request_id=previous_id;
      SET result_code='resume',epoch_value=latest;
      LEAVE work;
    END IF;
    IF owner_worker IS NULL THEN
      INSERT INTO player_owner_guard(character_id,owner_instance_id,player_owner_epoch) VALUES(who,worker_id,1);
    END IF;
    SET epoch_value=latest+1;
    INSERT INTO player_entry_request(character_id,request_id,space_id,connection_id,
      reconnect,session_epoch,state) VALUES(who,rid,target,conn,reconnecting,epoch_value,'PENDING');
    IF match_key<>0 THEN INSERT INTO player_entry_match VALUES(who,rid,match_key); END IF;
    UPDATE player_character SET session_epoch=epoch_value WHERE character_id=who;
  END;
  COMMIT;
  SELECT JSON_OBJECT('code',result_code,'reason',result_reason,
    'epoch',IFNULL(epoch_value,0),'previous_request',previous_id,
    'previous_connection',previous_conn,'previous_space',previous_space,
    'previous_reconnect',previous_reconnect,'previous_match',IFNULL(previous_match,0));
END//
DELIMITER ;
