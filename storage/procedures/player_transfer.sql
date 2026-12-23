-- 在角色主写库按数据库租约与角色写权交接持久业务，保留原交接号供重试与审计。
SOURCE storage/tables/control_guard.sql
-- 排空针对进程启动身份。首次取得角色及角色迁入与此标记串行。
CREATE TABLE IF NOT EXISTS player_worker_drain (
  instance_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  started_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS player_transfer (
  transfer_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  character_id BIGINT UNSIGNED NOT NULL,
  source_instance VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  target_instance VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  old_epoch BIGINT UNSIGNED NOT NULL,
  control_term BIGINT UNSIGNED NOT NULL,
  committed_at DATETIME(6) NOT NULL DEFAULT CURRENT_TIMESTAMP(6),
  UNIQUE(character_id,old_epoch)
) ENGINE=InnoDB;

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_move_player(IN op VARCHAR(12), IN args JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE xid,caller,holder,src,dst,owner_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE candidate,revision,term,who,epoch,prior,moved_character BIGINT UNSIGNED;
  DECLARE expiry DATETIME(6);
  DECLARE result JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET xid=args->>'$.transfer_id',who=args->>'$.character',caller=args->>'$.holder',
      candidate=args->>'$.candidate',src=args->>'$.source',dst=args->>'$.target',
      prior=args->>'$.epoch';
  START TRANSACTION;
  IF op IN ('move','drain') THEN
    SELECT holder_instance_id,control_term,candidate_revision,expires_at
      INTO holder,term,revision,expiry FROM control_guard WHERE shard_id=1 FOR UPDATE;
    IF caller IS NULL OR candidate IS NULL OR candidate=0 OR candidate<revision OR
       ((revision<>candidate OR holder<>caller) AND expiry>SYSDATE(6)) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='player control lease fenced';
    END IF;
    IF expiry<=SYSDATE(6) THEN SET term=term+1; END IF;
    UPDATE control_guard SET holder_instance_id=caller,control_term=term,candidate_revision=candidate,
      expires_at=TIMESTAMPADD(SECOND,12,SYSDATE(6)) WHERE shard_id=1;
  END IF;
  IF op='drain' THEN
    IF src IS NULL OR src='' OR src=dst OR EXISTS(SELECT 1 FROM player_worker_drain WHERE instance_id=dst) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid player drain target';
    END IF;
    INSERT IGNORE INTO player_worker_drain(instance_id) VALUES(src);
    SELECT COALESCE(JSON_ARRAYAGG(JSON_ARRAY(character_id,player_owner_epoch)),JSON_ARRAY()) INTO result
      FROM (SELECT character_id,player_owner_epoch FROM player_owner_guard WHERE owner_instance_id=src AND active
            ORDER BY character_id LIMIT 8) batch;
  ELSEIF op='move' THEN
    SELECT owner_instance_id,player_owner_epoch INTO owner_id,epoch FROM player_owner_guard
      WHERE character_id=who AND active FOR UPDATE;
    IF EXISTS(SELECT 1 FROM player_transfer WHERE transfer_id=xid FOR UPDATE) THEN
      IF NOT EXISTS(SELECT 1 FROM player_transfer WHERE transfer_id=xid AND character_id=who
          AND source_instance=src AND target_instance=dst AND old_epoch=prior) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='player transfer parameter conflict';
      END IF;
    ELSE
      IF owner_id IS NULL OR NOT(owner_id <=> src) OR NOT(epoch <=> prior)
          OR dst IS NULL OR dst='' OR dst=src OR xid IS NULL OR xid=''
          OR EXISTS(SELECT 1 FROM player_worker_drain WHERE instance_id=dst) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='player owner fenced';
      END IF;
      -- 与选角、入场使用相同锁序。只有实际转属才独占该角色的会话行，
      -- 允许已持有共享会话锁的短事务在旧写权下先完成受理。
      SELECT character_id INTO moved_character FROM player_character WHERE character_id=who FOR UPDATE;
      IF moved_character IS NULL THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='player identity missing';
      END IF;
      INSERT INTO player_transfer(transfer_id,character_id,source_instance,target_instance,old_epoch,control_term)
        VALUES(xid,who,src,dst,epoch,term);
      UPDATE player_owner_guard SET owner_instance_id=dst,player_owner_epoch=epoch+1 WHERE character_id=who;
    END IF;
  ELSEIF op<>'query' THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='unknown player transfer operation';
  END IF;
  IF op<>'drain' THEN
    SELECT JSON_OBJECT('transfer_id',transfer_id,'character',character_id,'source',source_instance,
      'target',target_instance,'old_epoch',old_epoch,'new_epoch',old_epoch+1,'state','COMMITTED')
    INTO result FROM player_transfer WHERE transfer_id=xid AND character_id=who;
  END IF;
  COMMIT;
  SELECT result;
END//
DELIMITER ;
