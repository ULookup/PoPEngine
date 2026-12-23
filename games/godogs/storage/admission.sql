-- 在已有控制守卫的世界分片安装游戏方的准入配置、角色席位和幂等预约过程。
CREATE TABLE IF NOT EXISTS admission_space (
  space_id BIGINT UNSIGNED PRIMARY KEY,
  seat_limit BIGINT UNSIGNED NOT NULL,
  spawn_x FLOAT NOT NULL,
  spawn_y FLOAT NOT NULL,
  spawn_z FLOAT NOT NULL,
  require_grant BOOLEAN NOT NULL DEFAULT FALSE
) ENGINE=InnoDB;

-- 只有游戏配置为需授权的 Space 才读取此表。游戏使用自己的规则决定授权。
CREATE TABLE IF NOT EXISTS admission_grant (
  space_id BIGINT UNSIGNED NOT NULL,
  character_id BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(space_id,character_id),
  FOREIGN KEY(space_id) REFERENCES admission_space(space_id)
) ENGINE=InnoDB;

-- 由游戏以授权座位设置的首次出生点。已保存的人物位置优先。
CREATE TABLE IF NOT EXISTS godogs_spawn (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  x FLOAT NOT NULL,
  z FLOAT NOT NULL
) ENGINE=InnoDB;

-- 已落地的位置与离场结论相互独立，查询旧离场号不覆盖新控制。
CREATE TABLE IF NOT EXISTS godogs_last_position (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  space_id BIGINT UNSIGNED NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL,
  x FLOAT NOT NULL, y FLOAT NOT NULL, z FLOAT NOT NULL,
  body_yaw FLOAT NOT NULL, view_pitch FLOAT NOT NULL, stance INT UNSIGNED NOT NULL,
  -- 仅真正离场时保存与该位置同一冻结时刻的生命摘要。失联不覆盖。
  offline_state VARCHAR(256) CHARACTER SET ascii NOT NULL DEFAULT ''
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS godogs_leave (
  character_id BIGINT UNSIGNED NOT NULL,
  request_id BIGINT UNSIGNED NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL,
  space_id BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(character_id,request_id)
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS godogs_disconnect (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  initial_epoch BIGINT UNSIGNED NOT NULL,
  dropped_epoch BIGINT UNSIGNED NOT NULL,
  deadline_ms BIGINT NOT NULL
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS admission_seat (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  space_id BIGINT UNSIGNED NOT NULL,
  account_id BIGINT UNSIGNED NOT NULL,
  request_id BIGINT UNSIGNED NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL,
  connection_id CHAR(32) NOT NULL,
  has_avatar BOOLEAN NOT NULL DEFAULT FALSE,
  avatar_owner_epoch BIGINT UNSIGNED NOT NULL DEFAULT 1,
  last_avatar_transfer VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin,
  state ENUM('RESERVED','ACTIVE','CANCELLED','LEFT') NOT NULL,
  reason VARCHAR(96) NOT NULL DEFAULT '',
  worker_instance_id VARCHAR(96) NOT NULL,
  owner_epoch BIGINT UNSIGNED NOT NULL,
  spawn_x FLOAT NOT NULL,
  spawn_y FLOAT NOT NULL,
  spawn_z FLOAT NOT NULL,
  published_tick BIGINT UNSIGNED NOT NULL DEFAULT 0,
  INDEX(space_id,state)
) ENGINE=InnoDB DEFAULT CHARSET=ascii COLLATE=ascii_bin;

-- Match 在组员均接受时一次预留整组容量。Control 在普通准入事务中将预约转换为实际席位。
-- 不同目标 Space 的普通入场和整队预约也须对同一角色串行，即使该角色尚无席位行。
CREATE TABLE IF NOT EXISTS admission_character_guard (
  character_id BIGINT UNSIGNED PRIMARY KEY
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS admission_match_seat (
  match_id BIGINT UNSIGNED NOT NULL,
  character_id BIGINT UNSIGNED NOT NULL,
  space_id BIGINT UNSIGNED NOT NULL,
  state ENUM('HELD','CLAIMED','ENTERED','RELEASED') NOT NULL,
  held_character BIGINT UNSIGNED GENERATED ALWAYS AS
    (IF(state='HELD',character_id,NULL)) STORED,
  PRIMARY KEY(match_id,character_id),
  UNIQUE(held_character),
  INDEX(space_id,state),
  INDEX(character_id,state)
) ENGINE=InnoDB;

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_world_admission_v2(
  IN op VARCHAR(12), IN caller VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin,
  IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN target BIGINT UNSIGNED,
  IN rid BIGINT UNSIGNED, IN conn CHAR(32) CHARACTER SET ascii COLLATE ascii_bin,
  IN epoch_value BIGINT UNSIGNED, IN asked_instance VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin,
  IN asked_owner BIGINT UNSIGNED, IN ack_tick BIGINT UNSIGNED,
  IN candidate BIGINT UNSIGNED, IN expected_term BIGINT UNSIGNED, IN asked_match BIGINT UNSIGNED)
SQL SECURITY INVOKER
proc: BEGIN
  DECLARE holder, current_worker, last_id, pending_id, saved_worker
    VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE expiry DATETIME(6);
  DECLARE db_candidate, db_term, current_epoch, capacity, previous_space, previous_epoch, previous_id,
          previous_account, previous_owner, confirmed_tick BIGINT UNSIGNED;
  DECLARE previous_conn CHAR(32) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE previous_state VARCHAR(12);
  DECLARE previous_reason VARCHAR(96);
  DECLARE occupied, needs_grant, route_ready BOOLEAN;
  DECLARE held_space, held_match BIGINT UNSIGNED;
  DECLARE x,y,z FLOAT;
  DECLARE result_code VARCHAR(12) DEFAULT 'ready';
  DECLARE result_reason VARCHAR(96) DEFAULT '';
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  work: BEGIN
    -- 控制持有者和承载行先于席位加锁。席位容量按目标 Space 串行统计。
    SELECT holder_instance_id,expires_at,candidate_revision,control_term
      INTO holder,expiry,db_candidate,db_term FROM control_guard
      WHERE shard_id=1 FOR SHARE;
    SELECT worker_instance_id,owner_epoch,last_transfer,pending_transfer
      INTO current_worker,current_epoch,last_id,pending_id FROM space_guard
      WHERE space_id=target FOR UPDATE;
    SELECT seat_limit,spawn_x,spawn_y,spawn_z,require_grant INTO capacity,x,y,z,needs_grant
      FROM admission_space WHERE space_id=target FOR SHARE;
    INSERT INTO admission_character_guard VALUES(who)
      ON DUPLICATE KEY UPDATE character_id=who;
    SELECT space_id,session_epoch,request_id,account_id,connection_id,state,has_avatar,
           worker_instance_id,owner_epoch,published_tick,reason INTO previous_space,previous_epoch,
           previous_id,previous_account,previous_conn,previous_state,occupied,
           saved_worker,previous_owner,confirmed_tick,previous_reason
      FROM admission_seat WHERE character_id=who FOR UPDATE;
    IF NOT(holder <=> caller) OR NOT(db_term <=> expected_term) OR
       NOT(db_candidate <=> candidate) OR NOT(candidate>0 AND expected_term>0) OR
       expiry IS NULL OR expiry<=SYSDATE(6) THEN
      SET result_code='retry',result_reason='control_fenced'; LEAVE work;
    END IF;
    SET route_ready=NOT(current_worker IS NULL OR pending_id IS NOT NULL OR
       (current_epoch<>1 AND last_id IS NULL) OR
       (last_id IS NOT NULL AND NOT EXISTS (SELECT 1 FROM space_transfer
         WHERE transfer_id=last_id AND state IN ('ACTIVATED','CLEANED') AND space_id=target
           AND new_epoch=current_epoch AND target_instance=current_worker)));
    IF EXISTS(SELECT 1 FROM avatar_transfer WHERE active_character=who) THEN
      SET result_code='retry',result_reason='map_transfer_in_progress'; LEAVE work;
    END IF;
    IF previous_epoch>epoch_value OR
       (epoch_value=previous_epoch AND (previous_id<>rid OR previous_conn<>conn
          OR previous_space<>target OR previous_account<>acct)) THEN
      SET result_code='rejected',result_reason='session_superseded'; LEAVE work;
    END IF;
    IF op='reserve' THEN
      IF previous_epoch=epoch_value THEN
        IF previous_state='CANCELLED' THEN
          SET result_code='rejected',result_reason=previous_reason; LEAVE work;
        END IF;
        IF NOT route_ready THEN
          SET result_code='retry',result_reason='space_unavailable'; LEAVE work;
        END IF;
        -- 同一席位重查采用当前已激活的 Worker，出生点使用首次预约值。
        SELECT spawn_x,spawn_y,spawn_z INTO x,y,z FROM admission_seat WHERE character_id=who;
        IF saved_worker<>current_worker OR previous_owner<>current_epoch THEN
          SET confirmed_tick=0;
          UPDATE admission_seat SET worker_instance_id=current_worker,
            owner_epoch=current_epoch,published_tick=0 WHERE character_id=who;
        END IF;
      ELSE
        IF previous_space<>target AND (occupied OR previous_state='RESERVED') THEN
          SET result_code='rejected',result_reason='already_in_other_space'; LEAVE work;
        END IF;
        IF IFNULL(occupied,FALSE) THEN
          -- 已占用的席位允许重绑；地图的准入设置仅约束第一次占位。
          SELECT spawn_x,spawn_y,spawn_z INTO x,y,z
            FROM admission_seat WHERE character_id=who;
        ELSEIF capacity IS NULL THEN
          SET result_code='rejected',result_reason='space_not_admitted';
        ELSE
          SELECT space_id,match_id INTO held_space,held_match FROM admission_match_seat
            WHERE held_character=who FOR UPDATE;
          IF IFNULL(held_match,0)<>asked_match THEN
            SET result_code='rejected',result_reason='match_reservation_mismatch';
          ELSEIF held_space IS NOT NULL AND held_space<>target THEN
            SET result_code='rejected',result_reason='match_reserved_elsewhere';
          ELSEIF needs_grant AND NOT EXISTS(
              SELECT 1 FROM admission_grant WHERE space_id=target AND character_id=who FOR SHARE) THEN
            SET result_code='rejected',result_reason='space_grant_required';
          ELSEIF held_space IS NULL AND
              (SELECT COUNT(*) FROM admission_seat WHERE space_id=target AND (has_avatar OR state='RESERVED'))
              +(SELECT COUNT(*) FROM admission_match_seat WHERE space_id=target AND state='HELD')
              +(SELECT COUNT(*) FROM avatar_transfer WHERE target_space=target AND state IN ('PREPARING','COPYING'))>=capacity THEN
            SET result_code='rejected',result_reason='space_full';
          END IF;
        END IF;
        IF result_code='ready' AND NOT route_ready THEN
          SET result_code='retry',result_reason='space_unavailable'; LEAVE work;
        END IF;
        IF NOT IFNULL(occupied,FALSE) AND result_code='ready' THEN
          SELECT s0.x,s0.z INTO x,z FROM godogs_spawn s0
            WHERE s0.character_id=who;
          SELECT x0.x,x0.y,x0.z INTO x,y,z FROM godogs_last_position x0
            WHERE x0.character_id=who AND x0.space_id=target;
        END IF;
        SET confirmed_tick=0;
        INSERT INTO admission_seat(character_id,space_id,account_id,request_id,session_epoch,
          connection_id,state,reason,worker_instance_id,owner_epoch,spawn_x,spawn_y,spawn_z)
          VALUES(who,target,acct,rid,epoch_value,conn,IF(result_code='ready','RESERVED','CANCELLED'),
            result_reason,IFNULL(current_worker,''),IFNULL(current_epoch,0),IFNULL(x,0),IFNULL(y,0),IFNULL(z,0))
          ON DUPLICATE KEY UPDATE space_id=target,account_id=acct,request_id=rid,
            session_epoch=epoch_value,connection_id=conn,
            state=IF(result_code='ready','RESERVED','CANCELLED'),reason=result_reason,
            worker_instance_id=IFNULL(current_worker,''),owner_epoch=IFNULL(current_epoch,0),
            spawn_x=IFNULL(x,0),spawn_y=IFNULL(y,0),spawn_z=IFNULL(z,0),published_tick=0;
        IF held_space=target AND result_code='ready' THEN
          UPDATE admission_match_seat SET state='CLAIMED' WHERE held_character=who;
        END IF;
      END IF;
    ELSE
      IF NOT route_ready THEN
        SET result_code='retry',result_reason='space_unavailable'; LEAVE work;
      END IF;
      IF previous_epoch IS NULL OR previous_epoch<>epoch_value THEN
        SET result_code='rejected',result_reason='unknown_reservation'; LEAVE work;
      END IF;
      IF current_worker<>asked_instance OR current_epoch<>asked_owner OR
         saved_worker<>current_worker OR previous_owner<>current_epoch THEN
        SET result_code='retry',result_reason='owner_changed'; LEAVE work;
      END IF;
      SELECT spawn_x,spawn_y,spawn_z INTO x,y,z FROM admission_seat WHERE character_id=who;
      IF op='cancel' THEN
        IF previous_state='ACTIVE' THEN
          SET result_code='retry',result_reason='query_active_session'; LEAVE work;
        END IF;
        -- 重连被拒绝时保留原 Avatar 的席位，首次入场拒绝后归还容量。
        UPDATE admission_seat SET state='CANCELLED',reason='reservation_cancelled' WHERE character_id=who;
        UPDATE admission_match_seat SET state='RELEASED'
          WHERE character_id=who AND space_id=target AND state='CLAIMED';
      ELSEIF op='finish' AND ack_tick>0 THEN
        IF previous_state='CANCELLED' THEN
          SET result_code='rejected',result_reason=previous_reason; LEAVE work;
        END IF;
        IF confirmed_tick=0 THEN SET confirmed_tick=ack_tick; END IF;
        UPDATE admission_seat SET state='ACTIVE',has_avatar=TRUE,published_tick=confirmed_tick
          WHERE character_id=who;
        UPDATE admission_match_seat SET state='ENTERED'
          WHERE character_id=who AND space_id=target AND state='CLAIMED';
      ELSE
        SET result_code='rejected',result_reason='invalid_completion'; LEAVE work;
      END IF;
    END IF;
  END;
  COMMIT;
  SELECT JSON_OBJECT('code',result_code,'reason',result_reason,'instance',current_worker,
    'owner',current_epoch,'x',x,'y',y,'z',z,'tick',IFNULL(confirmed_tick,0));
END//
DELIMITER ;

SOURCE storage/procedures/avatar_transfer.sql
SOURCE storage/procedures/godogs_presence.sql
SOURCE storage/procedures/godogs_truck.sql
