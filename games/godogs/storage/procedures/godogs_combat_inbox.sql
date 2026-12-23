-- Platform 独占受理记录及其执行依赖。先以短事务接管重试，再按冲突对象执行资产事务。
-- seq 只用于本站排队，重放始终核对原场景、实例、代次、原单和裁定内容。
CREATE TABLE IF NOT EXISTS godogs_combat_inbox (
  seq BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  category INT NOT NULL, source_id BIGINT UNSIGNED NOT NULL, request_id BIGINT UNSIGNED NOT NULL,
  space_id BIGINT UNSIGNED NOT NULL, owner_epoch BIGINT UNSIGNED NOT NULL,
  worker_id VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  account_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  session_epoch BIGINT UNSIGNED NOT NULL, action_id INT NOT NULL,
  accepted_ms BIGINT UNSIGNED NOT NULL, received_us BIGINT UNSIGNED NOT NULL,
  decision JSON NOT NULL, applied BOOLEAN NOT NULL DEFAULT FALSE,
  retry_ms BIGINT UNSIGNED NOT NULL DEFAULT 0, attempts INT UNSIGNED NOT NULL DEFAULT 0,
  UNIQUE(category,source_id,request_id), KEY ready(applied,seq),
  KEY scene_pending(space_id,applied,seq), KEY history(category,seq),
  CHECK(category IN (1,2,3))
) ENGINE=InnoDB;

-- 原号指向整组收件，执行之后仍可按任一成员查询。成员游标与收件号单独递增。
CREATE TABLE IF NOT EXISTS godogs_combat_member (
  member_seq BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  seq BIGINT UNSIGNED NOT NULL, category INT NOT NULL, source_id BIGINT UNSIGNED NOT NULL,
  request_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL, action_id INT NOT NULL,
  root_id BIGINT UNSIGNED NOT NULL DEFAULT 0,
  UNIQUE(category,source_id,request_id), KEY by_receipt(seq), KEY history(category,member_seq),
  KEY by_root(category,source_id,root_id),
  FOREIGN KEY(seq) REFERENCES godogs_combat_inbox(seq), CHECK(category IN (1,2,3))
) ENGINE=InnoDB;

-- 已存在的独立收件各占一个成员号。只补缺失映射，不改原单、判断内容和执行阶段。
INSERT INTO godogs_combat_member(seq,category,source_id,request_id,character_id,action_id)
  SELECT i.seq,i.category,i.source_id,i.request_id,i.character_id,i.action_id
  FROM godogs_combat_inbox i LEFT JOIN godogs_combat_member m ON m.seq=i.seq
  WHERE m.seq IS NULL ORDER BY i.seq;

-- 只为待执行单保存对象依赖。kind 与 CombatSchedule 的 Subject 一致。
CREATE TABLE IF NOT EXISTS godogs_combat_subject (
  seq BIGINT UNSIGNED NOT NULL, kind INT NOT NULL, subject_id BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(seq,kind,subject_id), KEY predecessor(kind,subject_id,seq),
  FOREIGN KEY(seq) REFERENCES godogs_combat_inbox(seq),
  CHECK(kind BETWEEN 1 AND 5 AND subject_id>0)
) ENGINE=InnoDB;

-- 只在受理和业务提交的尾部更新。成长和关键决定分别限流，执行途中不持有此行。
CREATE TABLE IF NOT EXISTS godogs_combat_capacity (
  space_id BIGINT UNSIGNED NOT NULL, growth BOOLEAN NOT NULL,
  pending_count INT NOT NULL DEFAULT 0,
  PRIMARY KEY(space_id,growth), CHECK(pending_count BETWEEN 0 AND 2048)
) ENGINE=InnoDB;

DELIMITER //
-- 首次受理验证发布者。旧归属仅在已明确转移时隔离，暂时不可写继续保留原单。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_accept(
  IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN sess BIGINT UNSIGNED,
  IN target BIGINT UNSIGNED, IN worker VARCHAR(96), IN owner_epoch_in BIGINT UNSIGNED,
  IN rid BIGINT UNSIGNED, IN op INT, IN qty INT, IN quoted BIGINT UNSIGNED,
  IN scene_valid INT, IN tool_in BIGINT UNSIGNED, IN slot_in INT, IN choices JSON,
  IN site_in INT, IN source_box BIGINT UNSIGNED, IN source_version BIGINT UNSIGNED,
  IN mat_in INT, IN ask_in INT, IN cargo_in BIGINT UNSIGNED, IN vehicle_owner_in BIGINT UNSIGNED,
  IN cargo_version_in BIGINT UNSIGNED, IN placement_in BIGINT UNSIGNED, IN scene_reason TEXT,
  IN scene_in JSON, IN subjects JSON, IN received_at BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE instant,source_key,receipt,current_epoch BIGINT UNSIGNED DEFAULT 0;
  DECLARE kind_in,stage_in,missing_count,moved_count INT DEFAULT 0;
  DECLARE original,command_in,extra,old_deaths,peers,entries,entry JSON;
  DECLARE actor_id,account_in,session_in BIGINT UNSIGNED DEFAULT 0;
  DECLARE member_op,idx INT DEFAULT 0;
  DECLARE prior,matched BOOLEAN DEFAULT FALSE;
  DECLARE current_worker,transfer_key VARCHAR(96);
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET instant=COALESCE(JSON_EXTRACT(scene_in,'$.instant'),0),
      source_key=IF(op>0,who,target),kind_in=IF(op>0,1,-op);
  IF op NOT IN (-3,-2,30,37,38,39,40,41,42,44,45,50,51) OR target NOT IN (101,102)
      OR rid=0 OR instant=0 OR scene_valid<>1 OR owner_epoch_in=0 OR worker=''
      OR (op>0 AND (who=0 OR acct=0 OR sess=0))
      OR JSON_TYPE(subjects)<>'ARRAY' OR JSON_LENGTH(subjects)=0
      OR (op BETWEEN 37 AND 39 AND (COALESCE(JSON_EXTRACT(scene_in,'$.world'),0)<>1
        OR COALESCE(JSON_LENGTH(scene_in,'$.escort'),0)=0))
      OR (op=-3 AND COALESCE(JSON_LENGTH(scene_in,'$.practice'),0)=0)
      OR (op=-2 AND COALESCE(JSON_LENGTH(scene_in,'$.hunt'),0)=0
        AND COALESCE(JSON_LENGTH(scene_in,'$.escort'),0)=0
        AND JSON_EXTRACT(scene_in,'$.bounty.id') IS NULL) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat journal input invalid';
  END IF;
  SET original=JSON_OBJECT('site',site_in,'box',source_box,'ver',source_version,'kind',mat_in,
      'ask',ask_in,'cargo',cargo_in,'owner',vehicle_owner_in,'cargo_ver',cargo_version_in,
      'placement',placement_in,'life',COALESCE(CAST(JSON_EXTRACT(scene_in,'$.life') AS UNSIGNED),0),
      'contract',COALESCE(CAST(JSON_EXTRACT(scene_in,'$.contract') AS UNSIGNED),0),
      'remains',COALESCE(CAST(JSON_EXTRACT(scene_in,'$.remains') AS UNSIGNED),0));
  IF op IN (50,51) THEN
    SET original=JSON_SET(original,'$.skill_root',COALESCE(CAST(JSON_EXTRACT(scene_in,'$.skill_root') AS UNSIGNED),0));
  END IF;
  SET peers=COALESCE(JSON_EXTRACT(scene_in,'$.peers'),JSON_ARRAY());
  IF JSON_TYPE(peers)<>'ARRAY' OR JSON_LENGTH(peers)>2047 OR
      (JSON_LENGTH(peers)>0 AND (op NOT IN (-2,30,40,41,42,44,45,50,51)
        OR COALESCE(JSON_EXTRACT(scene_in,'$.world'),0)<>1)) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat group input invalid';
  END IF;
  IF JSON_EXTRACT(scene_in,'$.wire') IS NOT NULL THEN
    SET original=JSON_SET(original,'$.wire',JSON_EXTRACT(scene_in,'$.wire'));
  END IF;
  SET scene_in=JSON_REMOVE(scene_in,'$.peers','$.wire'),
      command_in=JSON_OBJECT('qty',qty,'quoted',quoted,'tool',tool_in,'slot',slot_in,
        'choices',CAST(choices AS JSON),'intent',CAST(original AS JSON),'reason',scene_reason,
        'facts',CAST(scene_in AS JSON));
  IF JSON_LENGTH(peers)>0 THEN
    SET command_in=JSON_SET(command_in,'$.peers',CAST(peers AS JSON));
  END IF;
  SET entries=JSON_MERGE_PRESERVE(
    JSON_ARRAY(JSON_OBJECT('acct',acct,'who',who,'sess',sess,'rid',rid,'op',op,
        'intent',CAST(original AS JSON))),peers);
  -- 所有成员必须来自同一预定时刻。不允许同一原号或同一角色被拆成两笔提交。
  IF EXISTS(SELECT 1 FROM JSON_TABLE(peers,'$[*]' COLUMNS(
      person BIGINT UNSIGNED PATH '$.who' ERROR ON EMPTY,
      actor_acct BIGINT UNSIGNED PATH '$.acct' ERROR ON EMPTY,
      actor_sess BIGINT UNSIGNED PATH '$.sess' ERROR ON EMPTY,
      event_id BIGINT UNSIGNED PATH '$.rid' ERROR ON EMPTY,
      operation INT PATH '$.op' ERROR ON EMPTY,
      event_ms BIGINT UNSIGNED PATH '$.facts.instant' ERROR ON EMPTY,
      scene_owned INT PATH '$.facts.world' ERROR ON EMPTY,
      nested_member INT EXISTS PATH '$.peers')) p WHERE NOT COALESCE(
        p.event_id>0 AND p.event_ms=instant AND p.scene_owned=1 AND NOT p.nested_member
        AND ((p.operation=-2 AND p.person=0 AND p.actor_acct=0 AND p.actor_sess=0)
          OR (p.operation IN (30,40,41,42,44,45,50,51) AND p.person>0
            AND p.actor_acct>0 AND p.actor_sess>0)),FALSE))
    OR EXISTS(SELECT 1 FROM JSON_TABLE(entries,'$[*]' COLUMNS(
      person BIGINT UNSIGNED PATH '$.who', operation INT PATH '$.op')) p
      WHERE p.operation>0 GROUP BY p.person HAVING COUNT(*)>1) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat group member invalid';
  END IF;
  -- 原单预读可能早于并发转属。等待角色会话锁后需读取最新已提交归属。
  SET TRANSACTION ISOLATION LEVEL READ COMMITTED;
  START TRANSACTION;
  -- 正常路径只走一轮。失权前至多再查原号一次，处理在等待角色或场景锁时
  -- 先前提交已经被接管、随后又完成转属的并发重发。
  accept_event: LOOP
    -- 已接收后允许离线及换服查询。此处故意不用锁定读，不等执行中的慢资产事务。
    -- 无论是否已完成，按任一成员重送都必须匹配原组首单及全部决定。
    SELECT i.seq,IF(i.applied,2,1),i.category=kind_in AND i.source_id=source_key AND i.request_id=rid
        AND i.space_id=target AND i.owner_epoch=owner_epoch_in AND i.worker_id=worker
        AND i.account_id=acct AND i.character_id=who AND i.session_epoch=sess AND i.action_id=op
        AND i.accepted_ms=instant AND i.decision=command_in INTO receipt,stage_in,matched
      FROM godogs_combat_member m JOIN godogs_combat_inbox i ON i.seq=m.seq
      WHERE m.category=kind_in AND m.source_id=source_key AND m.request_id=rid;
    IF receipt<>0 THEN
      IF NOT (matched <=> TRUE) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat journal request conflict';
      END IF;
      LEAVE accept_event;
    END IF;
    IF stage_in IN (3,4) THEN LEAVE accept_event; END IF;
    -- 老版本已提交的原单早于收件表。只有完整匹配时才可在承载变更后返回成功。
    IF op=-2 THEN
      SELECT TRUE,accepted_ms=instant INTO prior,matched
        FROM godogs_world_event WHERE space_id=target AND request_id=rid;
    ELSEIF op>0 THEN
      SELECT TRUE,action_id=op AND space_id=target AND session_epoch=sess AND accepted_ms=instant
        AND requested_qty=qty AND requested_slot=slot_in AND requested_tool=tool_in
        AND requested_items=choices AND preview_version=quoted AND applied=scene_valid
        AND JSON_SET(market_request,
          '$.contract',CAST(JSON_UNQUOTE(JSON_EXTRACT(market_request,'$.contract')) AS UNSIGNED),
          '$.remains',CAST(JSON_UNQUOTE(JSON_EXTRACT(market_request,'$.remains')) AS UNSIGNED))=original
          INTO prior,matched
        FROM godogs_m3_order WHERE character_id=who AND request_id=rid;
    END IF;
    IF prior THEN
      -- 查询历史原单期间若并发收件已执行完成，回到组首比对，不能降为单条成功。
      IF EXISTS(SELECT 1 FROM godogs_combat_member
          WHERE category=kind_in AND source_id=source_key AND request_id=rid) THEN
        ITERATE accept_event;
      END IF;
      IF JSON_LENGTH(peers)>0 OR NOT (matched <=> TRUE) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat journal request conflict';
      END IF;
      SET stage_in=2;
      LEAVE accept_event;
    END IF;
    -- 升级前的 WAL 没有现场合同及委托结果。仅补入真正受本次死亡影响的
    -- 合同与退款人；普通怪死亡不加入任意护卫、雇主或其他委托人。
    IF COALESCE(JSON_EXTRACT(scene_in,'$.world'),0)<>1 AND op<>-3 THEN
      SELECT COALESCE(JSON_ARRAYAGG(h.person),JSON_ARRAY()) INTO old_deaths FROM JSON_TABLE(
        JSON_EXTRACT(scene_in,IF(op=-2,'$.hunt','$.hits')),'$[*]' COLUMNS(
        person BIGINT UNSIGNED PATH '$.victim',hp_after INT PATH '$.hp')) h
        WHERE h.hp_after=0 AND h.person<900000000;
      IF JSON_LENGTH(old_deaths)>0 THEN
        SELECT COALESCE(JSON_ARRAYAGG(JSON_ARRAY(1,e.employer_id)),JSON_ARRAY()) INTO extra
          FROM godogs_m5_escort e JOIN godogs_m5_slot s USING(contract_id)
          JOIN JSON_TABLE(old_deaths,'$[*]' COLUMNS(v BIGINT UNSIGNED PATH '$')) d
            ON s.guard_id=d.v OR e.employer_id=d.v
          WHERE e.space_id=target AND e.phase<3 AND s.stage<6;
        SET subjects=JSON_MERGE_PRESERVE(subjects,extra);
      END IF;
      IF op=-2 OR JSON_LENGTH(old_deaths)>0 OR EXISTS(SELECT 1 FROM JSON_TABLE(
          scene_in,'$.hits[*]' COLUMNS(species INT PATH '$.kind')) h WHERE h.species=3) THEN
        SET extra=NULL;
        SELECT JSON_ARRAY(JSON_ARRAY(1,hunter),JSON_ARRAY(4,hunt_id)) INTO extra
          FROM godogs_bounty WHERE space_id=target AND stage BETWEEN 1 AND 3
          ORDER BY hunt_id DESC LIMIT 1;
        IF extra IS NOT NULL THEN SET subjects=JSON_MERGE_PRESERVE(subjects,extra); END IF;
      END IF;
    END IF;
    -- 先角色、后场景，与离场同序。角色转属持有同一会话行的独占锁。
    -- 收件只共享实际参与者的会话行，不持有发奖所需的资产行锁。
    SELECT COALESCE(SUM(c.character_id IS NULL),0) INTO missing_count
      FROM JSON_TABLE(subjects,'$[*]' COLUMNS(
        scope_kind INT PATH '$[0]',person BIGINT UNSIGNED PATH '$[1]')) r
      LEFT JOIN phase6_player.player_character c FORCE INDEX (PRIMARY) ON c.character_id=r.person
      WHERE r.scope_kind IN (1,5) FOR SHARE OF c;
    SELECT worker_instance_id,owner_epoch,pending_transfer
      INTO current_worker,current_epoch,transfer_key FROM space_guard WHERE space_id=target FOR SHARE;
    IF current_epoch>owner_epoch_in OR (current_epoch=owner_epoch_in AND BINARY current_worker<>BINARY worker) THEN
      SET stage_in=3;
      ITERATE accept_event;
    END IF;
    IF current_epoch<>owner_epoch_in OR (transfer_key IS NOT NULL AND NOT EXISTS(
        SELECT 1 FROM space_transfer WHERE transfer_id=transfer_key AND source_instance=worker
          AND old_epoch=owner_epoch_in AND state IN ('PREPARING','COPYING') FOR SHARE)) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat handover pending';
    END IF;
    IF missing_count>0 THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat character binding pending';
    END IF;
    -- 以受理时主写库已提交的归属为准。明确转移与暂时未就绪分开处理，
    -- 显式只读 SELECT 避免条件子查询申请共享锁，等待另一笔奖励的资产更新。
    SELECT COUNT(*),COALESCE(SUM(g.active AND g.owner_instance_id<>worker),0)
      INTO missing_count,moved_count FROM JSON_TABLE(subjects,'$[*]' COLUMNS(
        scope_kind INT PATH '$[0]',person BIGINT UNSIGNED PATH '$[1]')) r
      LEFT JOIN phase6_player.player_owner_guard g ON g.character_id=r.person
      WHERE r.scope_kind IN (1,5) AND
        (g.character_id IS NULL OR NOT g.active OR g.owner_instance_id<>worker);
    IF moved_count>0 THEN
      SET stage_in=4;
      ITERATE accept_event;
    END IF;
    IF missing_count>0 THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat asset binding pending';
    END IF;
    -- 每个出手者都需通过原会话准入检查。一人失权，整组不能首次受理。
    SET idx=0;
    bindings: WHILE idx<JSON_LENGTH(entries) DO
      SET entry=JSON_EXTRACT(entries,CONCAT('$[',idx,']')),idx=idx+1,
          member_op=JSON_EXTRACT(entry,'$.op'),actor_id=JSON_EXTRACT(entry,'$.who'),
          account_in=JSON_EXTRACT(entry,'$.acct'),session_in=JSON_EXTRACT(entry,'$.sess');
      IF member_op<=0 THEN ITERATE bindings; END IF;
      IF EXISTS(SELECT 1 FROM phase6_player.player_character
          WHERE character_id=actor_id AND session_epoch>session_in FOR SHARE)
        OR EXISTS(SELECT 1 FROM admission_seat
          WHERE character_id=actor_id AND account_id=account_in AND session_epoch=session_in
            AND ((state='LEFT' AND NOT has_avatar)
              OR (state='ACTIVE' AND has_avatar AND space_id<>target)) FOR SHARE) THEN
        SET stage_in=4;
        ITERATE accept_event;
      END IF;
      IF NOT EXISTS(SELECT 1 FROM phase6_player.player_character
          WHERE character_id=actor_id AND account_id=account_in AND session_epoch=session_in
            AND has_session FOR SHARE)
        OR NOT EXISTS(SELECT 1 FROM admission_seat
          WHERE character_id=actor_id AND account_id=account_in AND session_epoch=session_in
            AND space_id=target AND worker_instance_id=worker AND owner_epoch=owner_epoch_in
            AND has_avatar AND state='ACTIVE' FOR SHARE) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat actor binding pending';
      END IF;
    END WHILE;
    INSERT INTO godogs_combat_capacity(space_id,growth) VALUES(target,op=-3)
      ON DUPLICATE KEY UPDATE pending_count=pending_count;
    -- 真实重启重放可能在旧事务提交前完成首次原号查询。拿到本场该类额度行
    -- 后，重新读取已提交的原号，再走上面的完整原文比对，避免二次占额和插入。
    IF EXISTS(SELECT 1 FROM godogs_combat_inbox
        WHERE category=kind_in AND source_id=source_key AND request_id=rid) THEN
      ITERATE accept_event;
    END IF;
    -- 成员号已属于别组或先前业务时，不能把重复的一部分当成整组已提交。
    IF EXISTS(SELECT 1 FROM JSON_TABLE(entries,'$[*]' COLUMNS(
        person BIGINT UNSIGNED PATH '$.who',event_id BIGINT UNSIGNED PATH '$.rid',
        operation INT PATH '$.op')) p JOIN godogs_combat_member m
        ON m.category=IF(p.operation>0,1,-p.operation)
          AND m.source_id=IF(p.operation>0,p.person,target) AND m.request_id=p.event_id)
      OR EXISTS(SELECT 1 FROM JSON_TABLE(peers,'$[*]' COLUMNS(
        person BIGINT UNSIGNED PATH '$.who',event_id BIGINT UNSIGNED PATH '$.rid',
        operation INT PATH '$.op')) p LEFT JOIN godogs_m3_order o
          ON p.operation>0 AND o.character_id=p.person AND o.request_id=p.event_id
        LEFT JOIN godogs_world_event w ON p.operation=-2 AND w.space_id=target
          AND w.request_id=p.event_id WHERE o.request_id IS NOT NULL OR w.request_id IS NOT NULL) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat journal request conflict';
    END IF;
    UPDATE godogs_combat_capacity SET pending_count=pending_count+1
      WHERE space_id=target AND growth=(op=-3) AND pending_count<2048;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat inbox full'; END IF;
    INSERT INTO godogs_combat_inbox(category,source_id,request_id,space_id,owner_epoch,
        worker_id,account_id,character_id,session_epoch,action_id,accepted_ms,received_us,decision)
      VALUES(kind_in,source_key,rid,target,owner_epoch_in,worker,acct,who,sess,op,instant,received_at,command_in);
    SET receipt=LAST_INSERT_ID(),stage_in=1;
    INSERT INTO godogs_combat_member(seq,category,source_id,request_id,character_id,action_id,root_id)
      SELECT receipt,IF(p.operation>0,1,-p.operation),IF(p.operation>0,p.person,target),
          p.event_id,p.person,p.operation,
          IF(p.operation IN (50,51) AND p.root_no>0 AND (p.event_id ^ 1)=p.root_no,p.root_no,0)
        FROM JSON_TABLE(entries,'$[*]' COLUMNS(
          person BIGINT UNSIGNED PATH '$.who',event_id BIGINT UNSIGNED PATH '$.rid',
          operation INT PATH '$.op',root_no BIGINT UNSIGNED PATH '$.intent.skill_root')) p;
    INSERT INTO godogs_combat_subject(seq,kind,subject_id)
      SELECT DISTINCT receipt,r.scope_kind,r.person FROM JSON_TABLE(subjects,'$[*]' COLUMNS(
        scope_kind INT PATH '$[0]',person BIGINT UNSIGNED PATH '$[1]')) r;
    LEAVE accept_event;
  END LOOP;
  COMMIT;
  SELECT JSON_OBJECT('request_id',rid,'seq',receipt,'outcome',stage_in);
END//

-- 只检查该角色或场景已受理的指定前缀，角色转场后仍可定位其旧订单。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_pending(
  IN target BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN boundary_in BIGINT UNSIGNED,
  IN critical_only BOOLEAN)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  IF who>0 THEN
    SELECT EXISTS(SELECT 1 FROM godogs_combat_subject
      WHERE (kind=1 OR (NOT critical_only AND kind=5)) AND subject_id=who
        AND (boundary_in=0 OR seq<=boundary_in));
  ELSE
    SELECT EXISTS(SELECT 1 FROM godogs_combat_inbox
      WHERE NOT applied AND (NOT critical_only OR category<>3) AND (target=0 OR space_id=target)
        AND (boundary_in=0 OR seq<=boundary_in));
  END IF;
END//

-- 无匹配记录只返回未知。查询本身无写副作用。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_status(
  IN worker VARCHAR(96), IN target BIGINT UNSIGNED, IN who BIGINT UNSIGNED,
  IN rid BIGINT UNSIGNED, IN op INT)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SELECT COALESCE((SELECT JSON_OBJECT('request_id',rid,'seq',i.seq,'outcome',IF(i.applied,2,1))
      FROM godogs_combat_member m JOIN godogs_combat_inbox i ON i.seq=m.seq
      WHERE m.category=IF(op>=0,1,-op) AND m.source_id=IF(op>=0,who,target)
        AND m.request_id=rid AND i.space_id=target AND m.character_id=who
        AND i.worker_id=worker AND m.action_id=op),
    JSON_OBJECT('request_id',rid,'seq',0,'outcome',0));
END//

-- 以受理序号补齐原单索引，包含在两轮分页之间完成的记录。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_recorded(
    IN who BIGINT UNSIGNED, IN after_seq BIGINT UNSIGNED, IN page_limit INT)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SET page_limit=GREATEST(1,LEAST(256,page_limit));
  -- 一个收件号可能横跨分页边界。成员游标不能用作待执行收件的等待上界。
  SELECT JSON_OBJECT('next',IF(COUNT(*)=page_limit,MAX(p.member_seq),
      GREATEST(after_seq,COALESCE((SELECT MAX(member_seq) FROM godogs_combat_member),0))),
    'through',COALESCE((SELECT MAX(seq) FROM godogs_combat_inbox),0),
    'rows',COALESCE(JSON_ARRAYAGG(JSON_OBJECT('who',p.character_id,'rid',p.request_id,
      'root',p.root_id)),JSON_ARRAY()))
    FROM (SELECT member_seq,character_id,request_id,root_id FROM godogs_combat_member
          WHERE category=1 AND member_seq>after_seq AND (who=0 OR character_id=who)
          ORDER BY member_seq LIMIT page_limit) p;
END//

-- 只领取没有更早冲突记录的一单。领取超时可重试，实际执行仍须独占该原单行。
-- growth_in=1 只取成长，0 只取关键记录。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_take(IN growth_in BOOLEAN)
SQL SECURITY INVOKER
BEGIN
  DECLARE receipt,now_at BIGINT UNSIGNED DEFAULT 0;
  DECLARE result_now JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET now_at=CAST(UNIX_TIMESTAMP(SYSDATE(3))*1000 AS UNSIGNED);
  START TRANSACTION;
  SELECT i.seq,JSON_OBJECT('seq',i.seq,'rid',i.request_id,'who',i.character_id,
      'op',i.action_id,'received_us',i.received_us) INTO receipt,result_now
    FROM godogs_combat_inbox i
    WHERE i.applied=FALSE AND i.retry_ms<=now_at
      AND (i.category=3)=growth_in AND NOT EXISTS(
      SELECT 1 FROM godogs_combat_subject a JOIN godogs_combat_subject b
        ON b.kind=a.kind AND b.subject_id=a.subject_id AND b.seq<a.seq WHERE a.seq=i.seq AND a.kind<>5)
    ORDER BY i.seq LIMIT 1 FOR UPDATE SKIP LOCKED;
  IF receipt>0 THEN
    UPDATE godogs_combat_inbox SET retry_ms=now_at+5000,attempts=attempts+1 WHERE seq=receipt;
  END IF;
  COMMIT;
  SELECT COALESCE(result_now,JSON_OBJECT('seq',0));
END//
DELIMITER ;
