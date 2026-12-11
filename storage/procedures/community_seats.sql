-- Control 在当前世界任期确认整组预约或释放。候选资格失效时保持原请求待恢复。
DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_community_seats(
  IN selected_match BIGINT UNSIGNED, IN holder VARCHAR(96), IN revision BIGINT UNSIGNED,
  IN expected_term BIGINT UNSIGNED)
SQL SECURITY INVOKER
proc: BEGIN
  DECLARE queue_key,target_space,capacity,party_size,db_revision,db_term,owner_epoch_value BIGINT UNSIGNED;
  DECLARE wants_grant BOOLEAN;
  DECLARE lease_expiry DATETIME(6);
  DECLARE db_holder,worker,pending_id,last_id VARCHAR(96);
  DECLARE match_state VARCHAR(16);
  DECLARE outcome VARCHAR(64) DEFAULT 'pending';
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET TRANSACTION ISOLATION LEVEL READ COMMITTED;
  START TRANSACTION;
  step: BEGIN
    SELECT holder_instance_id,candidate_revision,control_term,expires_at
      INTO db_holder,db_revision,db_term,lease_expiry FROM control_guard WHERE shard_id=1 FOR SHARE;
    IF NOT (db_holder<=>holder) OR NOT (db_revision<=>revision) OR NOT (db_term<=>expected_term)
      OR revision=0 OR expected_term=0 OR lease_expiry IS NULL OR lease_expiry<=SYSDATE(6) THEN
      SET outcome='control_fenced'; LEAVE step;
    END IF;
    SELECT queue_id INTO queue_key FROM community_match WHERE match_id=selected_match;
    SELECT queue_id INTO queue_key FROM community_queue WHERE queue_id=queue_key FOR UPDATE;
    SELECT state,space_id INTO match_state,target_space FROM community_match
      WHERE match_id=selected_match FOR UPDATE;
    IF match_state IS NULL OR match_state NOT IN ('RESERVING','CANCELLING') THEN
      SET outcome='already_handled'; LEAVE step;
    END IF;
    SELECT worker_instance_id,pending_transfer,last_transfer,owner_epoch
      INTO worker,pending_id,last_id,owner_epoch_value FROM space_guard WHERE space_id=target_space FOR UPDATE;
    IF match_state='CANCELLING' THEN
      UPDATE admission_match_seat SET state='RELEASED' WHERE match_id=selected_match AND state='HELD';
      CALL pop_community_end_match(selected_match,'cancelled_by_member');
      SET outcome='released'; LEAVE step;
    END IF;
    -- 世界主库状态暂不可用或容量不足时让出调度，下次沿同一 match_id 继续。
    UPDATE community_match SET retry_at=TIMESTAMPADD(SECOND,1,NOW(6)) WHERE match_id=selected_match;
    IF worker IS NULL OR pending_id IS NOT NULL OR (owner_epoch_value<>1 AND last_id IS NULL) OR
       (last_id IS NOT NULL AND NOT EXISTS(SELECT 1 FROM space_transfer WHERE
         transfer_id=last_id AND state IN ('ACTIVATED','CLEANED') AND space_id=target_space
         AND new_epoch=owner_epoch_value AND target_instance=worker)) THEN LEAVE step; END IF;
    SELECT seat_limit,require_grant INTO capacity,wants_grant
      FROM admission_space WHERE space_id=target_space FOR SHARE;
    SELECT COUNT(*) INTO party_size FROM community_applicant a JOIN community_ticket t
      ON t.ticket_id=a.ticket_id WHERE t.match_id=selected_match;
    IF capacity IS NULL OR party_size=0 OR
      (SELECT COUNT(*) FROM admission_seat WHERE space_id=target_space AND (has_avatar OR state='RESERVED'))+
      (SELECT COUNT(*) FROM admission_match_seat WHERE space_id=target_space AND state='HELD')+
      (SELECT COUNT(*) FROM avatar_transfer a WHERE a.target_space=target_space AND state IN ('PREPARING','COPYING'))+party_size>capacity
      THEN LEAVE step; END IF;
    INSERT INTO admission_character_guard(character_id)
      SELECT a.character_id FROM community_applicant a JOIN community_ticket t ON t.ticket_id=a.ticket_id
      WHERE t.match_id=selected_match ORDER BY a.character_id
      ON DUPLICATE KEY UPDATE admission_character_guard.character_id=a.character_id;
    IF wants_grant AND EXISTS(SELECT 1 FROM community_applicant a JOIN community_ticket t
        ON t.ticket_id=a.ticket_id WHERE t.match_id=selected_match AND NOT EXISTS(
          SELECT 1 FROM admission_grant g WHERE g.space_id=target_space AND g.character_id=a.character_id)) THEN
      CALL pop_community_end_match(selected_match,'space_grant_required');
      SET outcome='rejected'; LEAVE step;
    END IF;
    IF EXISTS(SELECT 1 FROM community_applicant a JOIN community_ticket t ON a.ticket_id=t.ticket_id
       JOIN admission_seat s ON s.character_id=a.character_id
       WHERE t.match_id=selected_match AND (s.has_avatar OR s.state='RESERVED')) THEN
      CALL pop_community_end_match(selected_match,'member_already_entered');
      SET outcome='rejected'; LEAVE step;
    END IF;
    INSERT INTO admission_match_seat(match_id,character_id,space_id,state)
      SELECT selected_match,a.character_id,target_space,'HELD'
      FROM community_applicant a JOIN community_ticket t ON t.ticket_id=a.ticket_id
      WHERE t.match_id=selected_match ORDER BY a.character_id;
    UPDATE community_match SET state='RESERVED' WHERE match_id=selected_match;
    UPDATE community_applicant a JOIN community_ticket t ON a.ticket_id=t.ticket_id
      SET a.active=FALSE WHERE t.match_id=selected_match;
    SET outcome='reserved';
  END;
  COMMIT;
  SELECT outcome;
END//
DELIMITER ;
