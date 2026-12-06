-- Match 在游戏指定队列中按报名顺序组合完整队伍，收齐确认后在同一世界事务预约席位。
DELIMITER //
-- 回收组局占用的匹配资格，已产生的正式席位由 Control 单独撤销。
CREATE PROCEDURE IF NOT EXISTS pop_community_end_match(IN selected_match BIGINT UNSIGNED, IN why VARCHAR(64))
SQL SECURITY INVOKER
BEGIN
  UPDATE community_match SET state='CANCELLED',reason=why WHERE match_id=selected_match;
  UPDATE community_ticket SET cancelled=TRUE WHERE match_id=selected_match;
  UPDATE community_applicant a JOIN community_ticket t ON a.ticket_id=t.ticket_id
    SET a.active=FALSE WHERE t.match_id=selected_match;
END//

-- 为每个可达人数保存最早出现的组合末项。组员一起进入，前方不合适的队伍继续排队。
CREATE PROCEDURE IF NOT EXISTS pop_community_form_match(
  IN queue_key BIGINT UNSIGNED, IN needed INT UNSIGNED, IN target_space BIGINT UNSIGNED)
SQL SECURITY INVOKER
form_match: BEGIN
  DECLARE finished BOOLEAN DEFAULT FALSE;
  DECLARE selected_match,candidate_ticket,combined BIGINT UNSIGNED;
  DECLARE party_size,idx INT UNSIGNED;
  DECLARE paths,previous_sizes JSON;
  DECLARE size_key VARCHAR(32);
  DECLARE candidates CURSOR FOR SELECT ticket_id,member_count FROM community_ticket
    WHERE queue_id=queue_key AND NOT cancelled AND match_id IS NULL ORDER BY ticket_id;
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET finished=TRUE;
  IF (SELECT COALESCE(SUM(member_count),0) FROM community_ticket
      WHERE queue_id=queue_key AND NOT cancelled AND match_id IS NULL)<needed THEN LEAVE form_match; END IF;
  SET paths=JSON_OBJECT('0',0);
  OPEN candidates;
  form: LOOP
    FETCH candidates INTO candidate_ticket,party_size;
    IF finished THEN LEAVE form; END IF;
    -- 只迭代加入本队前已可达的人数，一张申请单至多用一次。
    SET previous_sizes=JSON_KEYS(paths),idx=0;
    WHILE idx<JSON_LENGTH(previous_sizes) DO
      SET combined=CAST(JSON_UNQUOTE(JSON_EXTRACT(previous_sizes,CONCAT('$[',idx,']'))) AS UNSIGNED)+party_size;
      SET size_key=CONCAT('$."',combined,'"');
      IF combined<=needed AND NOT JSON_CONTAINS_PATH(paths,'one',size_key) THEN
        SET paths=JSON_SET(paths,size_key,candidate_ticket);
      END IF;
      SET idx=idx+1;
    END WHILE;
    IF JSON_CONTAINS_PATH(paths,'one',CONCAT('$."',needed,'"')) THEN LEAVE form; END IF;
  END LOOP;
  CLOSE candidates;
  IF finished THEN LEAVE form_match; END IF;
  INSERT INTO community_match(queue_id,space_id,state) VALUES(queue_key,target_space,'OFFERED');
  SET selected_match=LAST_INSERT_ID();
  WHILE needed>0 DO
    SET candidate_ticket=JSON_EXTRACT(paths,CONCAT('$."',needed,'"'));
    SELECT member_count INTO party_size FROM community_ticket WHERE ticket_id=candidate_ticket;
    UPDATE community_ticket SET match_id=selected_match WHERE ticket_id=candidate_ticket;
    SET needed=needed-party_size;
  END WHILE;
END//

CREATE PROCEDURE IF NOT EXISTS pop_community_match(
  IN op VARCHAR(32), IN who BIGINT UNSIGNED, IN gid BIGINT UNSIGNED,
  IN queue_key BIGINT UNSIGNED, IN ticket_key BIGINT UNSIGNED, OUT reply JSON)
SQL SECURITY INVOKER
matching: BEGIN
  DECLARE members_needed,party_size INT UNSIGNED;
  DECLARE restricted_queue,is_cancelled BOOLEAN;
  DECLARE target_space,owner_id,selected_match BIGINT UNSIGNED;
  DECLARE group_type,match_state,member_seat VARCHAR(16);
  DECLARE final_reason VARCHAR(64) DEFAULT '';
  SET reply=JSON_OBJECT('status','REJECTED','reason','unknown_match');
  IF op='QUERY_MATCH' AND ticket_key=0 THEN
    SELECT MAX(ticket_id) INTO ticket_key FROM community_applicant WHERE character_id=who;
  END IF;
  IF op<>'ENQUEUE' THEN
    SELECT t.queue_id INTO queue_key FROM community_ticket t JOIN community_applicant a
      ON a.ticket_id=t.ticket_id WHERE t.ticket_id=ticket_key AND a.character_id=who;
    -- SELECT INTO 无行时保留参数旧值，后续对申请人再次进行权威校验。
    IF NOT EXISTS(SELECT 1 FROM community_applicant
      WHERE ticket_id=ticket_key AND character_id=who) THEN LEAVE matching; END IF;
  END IF;
  -- 队列锁保护组局与接受顺序。席位容量与 Control 按同一条 space_guard 串行计算。
  SELECT required_players,space_id,require_eligibility INTO members_needed,target_space,restricted_queue
    FROM community_queue WHERE queue_id=queue_key FOR UPDATE;
  IF members_needed IS NULL THEN
    SET reply=JSON_OBJECT('status','REJECTED','reason','unknown_queue'); LEAVE matching;
  END IF;
  IF op='ENQUEUE' THEN
    SET party_size=1;
    IF gid<>0 THEN
      SELECT kind,leader_id INTO group_type,owner_id FROM community_group WHERE group_id=gid FOR UPDATE;
      IF IFNULL(owner_id,0)<>who OR group_type<>'PARTY' THEN
        SET reply=JSON_OBJECT('status','REJECTED','reason','leader_required'); LEAVE matching;
      END IF;
      SELECT COUNT(*) INTO party_size FROM community_member WHERE group_id=gid;
    END IF;
    IF party_size>members_needed THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','party_too_large'); LEAVE matching;
    END IF;
    IF EXISTS(SELECT 1 FROM community_applicant WHERE active AND (character_id=who OR
       character_id IN (SELECT character_id FROM community_member WHERE group_id=gid))) OR
       EXISTS(SELECT 1 FROM admission_seat WHERE (has_avatar OR state='RESERVED') AND
         (character_id=who OR character_id IN (SELECT character_id FROM community_member WHERE group_id=gid))) OR
       EXISTS(SELECT 1 FROM admission_match_seat WHERE state='HELD' AND (character_id=who OR
         character_id IN (SELECT character_id FROM community_member WHERE group_id=gid))) THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','already_queued_or_entered'); LEAVE matching;
    END IF;
    IF restricted_queue AND
        ((gid=0 AND NOT EXISTS(SELECT 1 FROM community_eligible WHERE queue_id=queue_key AND character_id=who))
        OR EXISTS(SELECT 1 FROM community_member m WHERE m.group_id=gid AND
          NOT EXISTS(SELECT 1 FROM community_eligible e WHERE e.queue_id=queue_key AND e.character_id=m.character_id))) THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','ineligible'); LEAVE matching;
    END IF;
    INSERT INTO community_ticket(queue_id,party_id,leader_id,member_count)
      VALUES(queue_key,gid,who,party_size);
    SET ticket_key=LAST_INSERT_ID();
    IF gid=0 THEN INSERT INTO community_applicant(ticket_id,character_id) VALUES(ticket_key,who);
    ELSE
      INSERT INTO community_applicant(ticket_id,character_id)
        SELECT ticket_key,character_id FROM community_member WHERE group_id=gid ORDER BY character_id;
    END IF;
    CALL pop_community_form_match(queue_key,members_needed,target_space);
  END IF;

  SELECT match_id,cancelled INTO selected_match,is_cancelled FROM community_ticket WHERE ticket_id=ticket_key;
  IF selected_match IS NOT NULL THEN
    SELECT state,space_id,reason INTO match_state,target_space,final_reason FROM community_match WHERE match_id=selected_match;
  END IF;
  IF op='CANCEL_MATCH' THEN
    IF selected_match IS NULL THEN
      UPDATE community_ticket SET cancelled=TRUE WHERE ticket_id=ticket_key;
      UPDATE community_applicant SET active=FALSE WHERE ticket_id=ticket_key;
      SET is_cancelled=TRUE;
    ELSEIF match_state IN ('RESERVED','CANCELLING') THEN
      IF NOT EXISTS(SELECT 1 FROM admission_match_seat
          WHERE match_id=selected_match AND character_id=who AND state='HELD' FOR UPDATE) THEN
        SET reply=JSON_OBJECT('status','REJECTED','reason','no_unused_reservation'); LEAVE matching;
      END IF;
      IF match_state='RESERVED' THEN
        UPDATE community_match SET state='CANCELLING',retry_at=NOW(6) WHERE match_id=selected_match;
        SET match_state='CANCELLING';
      END IF;
    ELSEIF match_state IN ('OFFERED','RESERVING') THEN
      -- 收齐接受与 Control 提交席位之间的取消在同一队列锁下决出先后。
      CALL pop_community_end_match(selected_match,'cancelled_by_member');
      SET is_cancelled=TRUE;
    END IF;
  ELSEIF op='ACCEPT_MATCH' THEN
    IF selected_match IS NULL OR is_cancelled OR match_state='CANCELLING' THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','not_offered'); LEAVE matching;
    END IF;
    IF match_state='OFFERED' THEN
      UPDATE community_applicant SET accepted=TRUE WHERE ticket_id=ticket_key AND character_id=who;
      IF NOT EXISTS(SELECT 1 FROM community_applicant a JOIN community_ticket t ON t.ticket_id=a.ticket_id
          WHERE t.match_id=selected_match AND NOT a.accepted) THEN
        UPDATE community_match SET state='RESERVING',retry_at=NOW(6) WHERE match_id=selected_match;
        SET match_state='RESERVING';
      END IF;
    END IF;
  END IF;
  SELECT state INTO member_seat FROM admission_match_seat
    WHERE match_id=selected_match AND character_id=who;
  SET reply=JSON_OBJECT('status','OK','ticket',ticket_key,'match',IFNULL(selected_match,0),'reason',final_reason,
    'space',IF(member_seat IN ('HELD','CLAIMED','ENTERED'),target_space,0),
    'state',CASE WHEN member_seat='ENTERED' THEN 'ENTERED' WHEN member_seat='CLAIMED' THEN 'ENTERING'
      WHEN is_cancelled OR member_seat='RELEASED' THEN 'CANCELLED'
      WHEN selected_match IS NULL THEN 'QUEUED' ELSE match_state END);
END//
DELIMITER ;
