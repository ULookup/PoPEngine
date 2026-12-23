-- 仅限同一隔离 MySQL 实例的开发服。跨角色库和现场库在一个事务内结算离场。
-- Gateway 只提供已认证连接的绑定。Scene 在提交之前已冻结角色的本步姿态。
DELIMITER //
CREATE PROCEDURE IF NOT EXISTS godogs_presence(
  IN op INT, IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED,
  IN target BIGINT UNSIGNED, IN rid BIGINT UNSIGNED,
  IN expected_epoch BIGINT UNSIGNED, IN worker VARCHAR(96),
  IN owner BIGINT UNSIGNED, IN cutoff BIGINT,
  IN px FLOAT, IN py FLOAT, IN pz FLOAT,
  IN body_angle FLOAT, IN view_angle FLOAT, IN posture INT UNSIGNED,
  IN saved_life VARCHAR(256) CHARACTER SET ascii)
SQL SECURITY INVOKER
BEGIN
  DECLARE valid, active_avatar, left_ok BOOLEAN DEFAULT FALSE;
  DECLARE latest, drop_epoch, owner_acct BIGINT UNSIGNED DEFAULT 0;
  DECLARE phase INT DEFAULT 0;
  DECLARE deadline BIGINT DEFAULT 0;
  DECLARE sx,sy,sz FLOAT DEFAULT 0;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  work: BEGIN
    SELECT account_id,session_epoch,has_session
      INTO owner_acct,latest,active_avatar
      FROM phase6_player.player_character WHERE character_id=who FOR UPDATE;
    IF owner_acct<>acct OR acct=0 THEN LEAVE work; END IF;
    -- 失联或正常离场后都从实际持久现场恢复，旧入口只提供首次默认场。
    IF op=0 THEN
      SET target=COALESCE((SELECT space_id FROM admission_seat
        WHERE character_id=who AND account_id=acct AND has_avatar),
        (SELECT space_id FROM godogs_last_position WHERE character_id=who),target);
    END IF;
    SELECT EXISTS(SELECT 1 FROM godogs_leave WHERE character_id=who
      AND request_id=rid AND space_id=target) INTO left_ok;
    IF op<>0 THEN
      IF op=4 AND left_ok THEN
        SET valid=TRUE;
        LEAVE work;
      END IF;
      IF latest<>expected_epoch OR NOT active_avatar OR NOT EXISTS (
        SELECT 1 FROM admission_seat s JOIN space_guard g ON g.space_id=s.space_id
        WHERE s.character_id=who AND s.account_id=acct AND s.space_id=target
          AND s.session_epoch=latest AND s.has_avatar AND s.state='ACTIVE'
          AND s.worker_instance_id=worker AND s.owner_epoch=owner
          AND g.worker_instance_id=worker AND g.owner_epoch=owner
          AND g.pending_transfer IS NULL FOR UPDATE)
        OR EXISTS (SELECT 1 FROM avatar_transfer WHERE active_character=who)
        THEN LEAVE work; END IF;
      IF op=1 AND cutoff>0 THEN
        -- 重连中再断，只更新失联的会话代次，绝不重算首次截止。
        INSERT INTO godogs_disconnect VALUES(who,latest,latest,cutoff)
          ON DUPLICATE KEY UPDATE dropped_epoch=latest;
        -- 断线暂停由 Scene 按现场时刻发布，与回连和到期事件保序。
      ELSEIF op=2 THEN
        DELETE FROM godogs_disconnect WHERE character_id=who;
      ELSEIF op IN (3,4) THEN
        IF op=3 AND NOT EXISTS (SELECT 1 FROM godogs_disconnect
          WHERE character_id=who AND deadline_ms<=UNIX_TIMESTAMP(NOW(3))*1000)
          THEN LEAVE work; END IF;
        IF saved_life IS NULL OR LENGTH(saved_life)%2<>0 OR UNHEX(saved_life) IS NULL THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Invalid offline life';
        END IF;
        INSERT INTO godogs_last_position(character_id,space_id,session_epoch,x,y,z,
          body_yaw,view_pitch,stance,offline_state)
          VALUES(who,target,latest,px,py,pz,body_angle,view_angle,posture,saved_life)
          ON DUPLICATE KEY UPDATE space_id=target,session_epoch=latest,
            x=px,y=py,z=pz,body_yaw=body_angle,view_pitch=view_angle,stance=posture,
            offline_state=IF(saved_life='',offline_state,saved_life);
        IF op=4 THEN
          INSERT INTO godogs_leave VALUES(who,rid,latest,target);
          SET left_ok=TRUE;
        END IF;
        DELETE FROM godogs_disconnect WHERE character_id=who;
        UPDATE admission_seat SET has_avatar=FALSE,state='LEFT',
          reason=IF(op=3,'expired','normal_leave')
          WHERE character_id=who AND session_epoch=latest;
        UPDATE phase6_player.player_character SET has_session=FALSE
          WHERE character_id=who AND session_epoch=latest;
        SET active_avatar=FALSE;
      ELSE
        LEAVE work;
      END IF;
    END IF;
    IF active_avatar THEN
      SELECT dropped_epoch,deadline_ms INTO drop_epoch,deadline
        FROM godogs_disconnect WHERE character_id=who;
      SET phase=IF(deadline=0,3,IF(drop_epoch=latest,1,2));
    ELSE
      SELECT a.x,a.y,a.z,4 INTO sx,sy,sz,phase
        FROM godogs_last_position a WHERE a.character_id=who AND a.space_id=target;
    END IF;
    SET valid=TRUE;
  END;
  COMMIT;
  SELECT JSON_OBJECT('space',target,'ok',valid+0,'control',phase,'left',left_ok+0,
         'deadline',deadline,'x',sx,'y',sy,'z',sz,'epoch',latest);
END//

-- 仅由 Platform 恢复进程退出后的成员页。原会话还在旧席位时才能标记失联，
-- 已迁移的席位只返回现有失联记录，重连、离场和正常冻结交接不产生新截止。
CREATE PROCEDURE IF NOT EXISTS godogs_takeover_presence(
  IN zone BIGINT UNSIGNED, IN worker VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin,
  IN epoch_in BIGINT UNSIGNED, IN json_in JSON)
SQL SECURITY INVOKER
takeover: BEGIN
  DECLARE src VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE old_epoch,person,sess,deadline,cutoff BIGINT UNSIGNED DEFAULT 0;
  DECLARE locked_count INT DEFAULT 0;
  DECLARE answer JSON;
  DECLARE finished BOOLEAN DEFAULT FALSE;
  DECLARE members CURSOR FOR
    SELECT DISTINCT page.who,page.session_no FROM JSON_TABLE(json_in,'$[*]' COLUMNS(
      who BIGINT UNSIGNED PATH '$[0]',session_no BIGINT UNSIGNED PATH '$[1]')) page
      WHERE page.who>0 AND page.session_no>0 ORDER BY page.who,page.session_no;
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET finished=TRUE;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET answer=JSON_ARRAY();
  IF json_in IS NULL OR JSON_TYPE(json_in)<>'ARRAY' OR JSON_LENGTH(json_in) NOT BETWEEN 1 AND 32
      OR zone=0 OR worker='' OR epoch_in=0 THEN
    SELECT answer;
    LEAVE takeover;
  END IF;

  SET TRANSACTION ISOLATION LEVEL READ COMMITTED;
  START TRANSACTION;
  -- 与离场、战斗收件同序，先稳定本页会话，再核实场景和最后一笔生效交接。
  SELECT COUNT(*) INTO locked_count FROM JSON_TABLE(json_in,'$[*]' COLUMNS(
      who BIGINT UNSIGNED PATH '$[0]',session_no BIGINT UNSIGNED PATH '$[1]')) page
    STRAIGHT_JOIN phase6_player.player_character c FORCE INDEX (PRIMARY)
      ON c.character_id=page.who AND c.session_epoch=page.session_no AND c.has_session
    FOR SHARE OF c;
  IF locked_count>0 THEN
    SELECT t.source_instance,t.old_epoch INTO src,old_epoch
      FROM space_guard g STRAIGHT_JOIN space_transfer t
        ON t.transfer_id=g.last_transfer AND t.space_id=g.space_id
      WHERE g.space_id=zone AND g.worker_instance_id=worker AND g.owner_epoch=epoch_in
        AND g.pending_transfer IS NULL AND t.target_instance=worker AND t.new_epoch=epoch_in
        AND t.source_instance<>worker AND t.old_epoch+1=t.new_epoch
        AND t.state IN ('COMMITTED','ACTIVATED','CLEANED')
        AND t.fencing_evidence->>'$.kind'='process-exit' FOR SHARE;
  END IF;
  IF src IS NOT NULL THEN
    SET cutoff=CAST(UNIX_TIMESTAMP(SYSDATE(3))*1000 AS UNSIGNED)+600000;
    OPEN members;
    member_loop: LOOP
      FETCH members INTO person,sess;
      IF finished THEN LEAVE member_loop; END IF;
      UPDATE admission_seat s JOIN phase6_player.player_character c
          ON c.character_id=s.character_id AND c.account_id=s.account_id
        SET s.worker_instance_id=worker,s.owner_epoch=epoch_in,s.published_tick=0
        WHERE s.character_id=person AND s.session_epoch=sess AND s.space_id=zone
          AND s.worker_instance_id=src AND s.owner_epoch=old_epoch
          AND c.session_epoch=sess AND c.has_session AND s.state='ACTIVE' AND s.has_avatar
          AND NOT EXISTS(SELECT 1 FROM avatar_transfer WHERE active_character=person);
      IF ROW_COUNT()=1 THEN
        INSERT INTO godogs_disconnect(character_id,initial_epoch,dropped_epoch,deadline_ms)
          VALUES(person,sess,sess,cutoff)
          ON DUPLICATE KEY UPDATE dropped_epoch=sess;
      END IF;
      SELECT MAX(d.deadline_ms) INTO deadline
        FROM godogs_disconnect d JOIN admission_seat s ON s.character_id=d.character_id
        JOIN phase6_player.player_character c ON c.character_id=s.character_id AND c.account_id=s.account_id
        WHERE s.character_id=person AND s.session_epoch=sess AND d.dropped_epoch=sess
          AND c.session_epoch=sess AND c.has_session AND s.state='ACTIVE' AND s.has_avatar
          AND s.space_id=zone AND s.worker_instance_id=worker AND s.owner_epoch=epoch_in
          AND NOT EXISTS(SELECT 1 FROM avatar_transfer WHERE active_character=person);
      IF deadline>0 THEN
        SET answer=JSON_ARRAY_APPEND(answer,'$',JSON_ARRAY(person,sess,deadline));
      END IF;
    END LOOP;
    CLOSE members;
  END IF;
  COMMIT;
  SELECT answer;
END//
DELIMITER ;
