-- 游戏服务登记或查询换图意图。Control 在世界任期内锁定两场和原席位，再提交新归属。
DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_avatar_transfer(IN op VARCHAR(16), IN req JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE xid,holder,src_worker,dst_worker,pending_a,pending_b VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE who,src,dst,old_gen,term,candidate,epoch_a,epoch_b,seat_sid,owner_gen,sess,capacity BIGINT UNSIGNED;
  DECLARE expiry DATETIME(6);
  DECLARE phase,seat_state VARCHAR(16); DECLARE occupied,needs_grant BOOLEAN;
  DECLARE x,y,z FLOAT; DECLARE reply JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET xid=req->>'$.transfer_id';
  START TRANSACTION;
  work: BEGIN
    IF op='request' THEN
      SET who=req->>'$.character',src=req->>'$.source',dst=req->>'$.target',old_gen=req->>'$.epoch';
      IF NOT who OR NOT src OR NOT dst OR src=dst OR NOT old_gen OR
         xid IS NULL OR xid NOT REGEXP '^[a-zA-Z0-9_.-]{1,96}$' THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid map transfer';
      END IF;
      INSERT INTO avatar_transfer(transfer_id,character_id,source_space,target_space,old_epoch,state,operator_id,audit_reason)
        VALUES(xid,who,src,dst,old_gen,'REQUESTED',req->>'$.operator_id',req->>'$.audit_reason') ON DUPLICATE KEY UPDATE transfer_id=xid;
      IF NOT EXISTS(SELECT 1 FROM avatar_transfer WHERE transfer_id=xid AND character_id=who
          AND source_space=src AND target_space=dst AND old_epoch=old_gen
          AND operator_id=req->>'$.operator_id' AND audit_reason=BINARY (req->>'$.audit_reason')) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='map transfer parameter conflict';
      END IF;
      IF NOT EXISTS(SELECT 1 FROM space_guard WHERE space_id=src) THEN
        UPDATE avatar_transfer SET state='CANCELLED',reason='unknown_source'
          WHERE transfer_id=xid AND state='REQUESTED';
      END IF;
      LEAVE work;
    END IF;
    IF op='query' THEN LEAVE work; END IF;
    IF op='next' THEN
      SET xid=(SELECT transfer_id FROM avatar_transfer WHERE source_space=CAST(req->>'$.space' AS UNSIGNED)
        AND state IN ('REQUESTED','PREPARING','COPYING','COMMITTED') ORDER BY
        FIELD(state,'COMMITTED','COPYING','PREPARING','REQUESTED'),created_at,transfer_id LIMIT 1);
      LEAVE work;
    END IF;
    SELECT holder_instance_id,control_term,candidate_revision,expires_at INTO holder,term,candidate,expiry
      FROM control_guard WHERE shard_id=1 FOR UPDATE;
    IF NOT(holder <=> req->>'$.holder') OR NOT(term <=> CAST(req->>'$.term' AS UNSIGNED))
       OR NOT(candidate <=> CAST(req->>'$.candidate' AS UNSIGNED)) OR expiry<=SYSDATE(6) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='control lease fenced';
    END IF;
    SELECT character_id,source_space,target_space,old_epoch INTO who,src,dst,old_gen
      FROM avatar_transfer WHERE transfer_id=xid;
    IF who IS NULL THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='unknown map transfer'; END IF;
    SELECT owner_epoch INTO epoch_a FROM space_guard WHERE space_id=LEAST(src,dst) FOR UPDATE;
    SELECT owner_epoch INTO epoch_b FROM space_guard WHERE space_id=GREATEST(src,dst) FOR UPDATE;
    SELECT worker_instance_id,pending_transfer INTO src_worker,pending_a FROM space_guard WHERE space_id=src;
    SELECT worker_instance_id,owner_epoch,pending_transfer INTO dst_worker,epoch_b,pending_b FROM space_guard WHERE space_id=dst;
    SELECT space_id,avatar_owner_epoch,session_epoch,state,has_avatar INTO seat_sid,owner_gen,sess,seat_state,occupied
      FROM admission_seat WHERE character_id=who FOR UPDATE;
    SELECT state INTO phase FROM avatar_transfer WHERE transfer_id=xid FOR UPDATE;
    IF op='prepare' AND phase='REQUESTED' THEN
      IF pending_a IS NOT NULL OR pending_b IS NOT NULL OR EXISTS(
          SELECT 1 FROM space_transfer WHERE space_id IN(src,dst) AND state='COMMITTED') THEN LEAVE work; END IF;
      SELECT seat_limit,spawn_x,spawn_y,spawn_z,require_grant INTO capacity,x,y,z,needs_grant
        FROM admission_space WHERE space_id=dst FOR SHARE;
      IF NOT(seat_sid <=> src) OR NOT(owner_gen <=> old_gen) OR seat_state<>'ACTIVE'
          OR NOT occupied OR src_worker IS NULL OR dst_worker IS NULL OR capacity IS NULL
          OR EXISTS(SELECT 1 FROM avatar_transfer WHERE active_character=who)
          OR (needs_grant AND NOT EXISTS(SELECT 1 FROM admission_grant WHERE space_id=dst AND character_id=who))
          OR (SELECT COUNT(*) FROM admission_seat WHERE space_id=dst AND (has_avatar OR state='RESERVED'))
           +(SELECT COUNT(*) FROM admission_match_seat WHERE space_id=dst AND state='HELD')
           +(SELECT COUNT(*) FROM avatar_transfer WHERE target_space=dst AND state IN('PREPARING','COPYING'))>=capacity THEN
        UPDATE avatar_transfer SET state='CANCELLED',reason='admission_refused' WHERE transfer_id=xid;
      ELSE
        UPDATE avatar_transfer SET state='PREPARING',session_epoch=sess,spawn_x=x,spawn_y=y,spawn_z=z WHERE transfer_id=xid;
      END IF;
    ELSEIF op='ready' AND phase='PREPARING' THEN
      UPDATE avatar_transfer SET state='COPYING' WHERE transfer_id=xid;
    ELSEIF op='cancel' AND phase IN ('PREPARING','COPYING') THEN
      UPDATE avatar_transfer SET state='CANCELLED',reason='source_exited_or_target_refused' WHERE transfer_id=xid;
    ELSEIF op='commit' AND phase='COPYING' THEN
      IF NOT(seat_sid <=> src) OR NOT(owner_gen <=> old_gen) OR pending_a IS NOT NULL OR pending_b IS NOT NULL OR
         NOT(src_worker <=> req->>'$.source_instance') OR NOT(dst_worker <=> req->>'$.target_instance') OR
         COALESCE(req->>'$.digest','') NOT REGEXP '^[0-9a-f]{64}$' OR JSON_TYPE(req->'$.carry')<>'OBJECT' THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='map transfer fenced';
      END IF;
      UPDATE admission_seat s JOIN avatar_transfer t ON t.transfer_id=xid
        SET s.space_id=dst,s.avatar_owner_epoch=old_gen+1,s.last_avatar_transfer=xid,s.spawn_x=t.spawn_x,
            s.spawn_y=t.spawn_y,s.spawn_z=t.spawn_z,s.worker_instance_id=dst_worker,
            s.owner_epoch=epoch_b,s.published_tick=0 WHERE s.character_id=who;
      UPDATE avatar_transfer SET state='COMMITTED',recovery_digest=req->>'$.digest',carry=req->'$.carry' WHERE transfer_id=xid;
    ELSEIF op='activate' AND phase='COMMITTED' THEN
      UPDATE avatar_transfer SET state='ACTIVATED' WHERE transfer_id=xid;
    END IF;
  END;
  SELECT result INTO reply FROM avatar_transfer_result WHERE transfer_id=xid;
  COMMIT;
  SELECT reply;
END//
DELIMITER ;
