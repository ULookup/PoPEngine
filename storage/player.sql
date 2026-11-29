-- 安装角色分片的归属、会话水位和稳定请求记录。角色由游戏服在所属分片登记。
CREATE TABLE IF NOT EXISTS player_character (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  account_id BIGINT UNSIGNED NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL DEFAULT 0,
  has_session BOOLEAN NOT NULL DEFAULT FALSE
) ENGINE=InnoDB;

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

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_player_entry(
  IN op VARCHAR(12), IN account_key BIGINT UNSIGNED,
  IN who BIGINT UNSIGNED, IN target BIGINT UNSIGNED,
  IN rid BIGINT UNSIGNED, IN conn CHAR(32) CHARACTER SET ascii COLLATE ascii_bin,
  IN reconnecting BOOLEAN, IN failure VARCHAR(96))
SQL SECURITY INVOKER
proc: BEGIN
  DECLARE owner_id, latest, epoch_value BIGINT UNSIGNED;
  DECLARE has_active BOOLEAN;
  DECLARE previous_state VARCHAR(12);
  DECLARE previous_conn CHAR(32) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE previous_id, previous_space BIGINT UNSIGNED;
  DECLARE previous_reconnect BOOLEAN;
  DECLARE result_code VARCHAR(12) DEFAULT 'ready';
  DECLARE result_reason VARCHAR(96) DEFAULT '';
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  work: BEGIN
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
          AND reconnect=reconnecting) THEN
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
    SELECT state,connection_id,request_id,space_id,reconnect
      INTO previous_state,previous_conn,previous_id,previous_space,previous_reconnect
      FROM player_entry_request
      WHERE character_id=who AND session_epoch=latest;
    IF (has_active OR previous_state IN ('ACTIVE','PENDING')) AND NOT reconnecting THEN
      SET result_code='rejected',result_reason='already_entering';
      LEAVE work;
    END IF;
    IF reconnecting AND (latest=0 OR previous_conn=conn OR
        (NOT has_active AND previous_state<>'PENDING')) THEN
      SET result_code='rejected',result_reason='new_connection_required';
      LEAVE work;
    END IF;
    IF previous_state='PENDING' THEN
      -- 连接已断开时，Player 仍可按原身份查明旧操作，再向新连接分配代次。
      SET result_code='resume',epoch_value=latest;
      LEAVE work;
    END IF;
    SET epoch_value=latest+1;
    INSERT INTO player_entry_request(character_id,request_id,space_id,connection_id,
      reconnect,session_epoch,state) VALUES(who,rid,target,conn,reconnecting,epoch_value,'PENDING');
    UPDATE player_character SET session_epoch=epoch_value WHERE character_id=who;
  END;
  COMMIT;
  SELECT JSON_OBJECT('code',result_code,'reason',result_reason,
    'epoch',IFNULL(epoch_value,0),'previous_request',previous_id,
    'previous_connection',previous_conn,'previous_space',previous_space,
    'previous_reconnect',previous_reconnect);
END//
DELIMITER ;
