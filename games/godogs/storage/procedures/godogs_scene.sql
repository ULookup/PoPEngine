-- 装载现场的合同参数和代次，异步执行 Scene 已决定的变更。
-- 原子性和去重由调用者 godogs_combat_execute 的事务、业务原单与世界事件号提供。
DELIMITER //

-- 恢复时取全部活动席位；正常登记时只取与本人有关的席位。
CREATE PROCEDURE IF NOT EXISTS godogs_scene_projection(
  IN zone BIGINT UNSIGNED, IN member_id BIGINT UNSIGNED, OUT projection JSON)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  DECLARE contracts,hunt JSON;
  SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT(
      'id',e.contract_id,'boss',e.employer_id,'seat',s.seat_no,'guard',COALESCE(s.guard_id,0),
      'site',e.site_id,'fee',e.fee,'start_x',e.start_x,'start_z',e.start_z,
      'goal_x',e.goal_x,'goal_z',e.goal_z,'far_cm',e.far_cm,'near_cm',e.near_cm,
      'circle_cm',e.circle_cm,'grace_ms',e.grace_ms,'restore_ms',e.restore_ms,'term_ms',e.term_ms,
      'stage',s.stage,'deadline',s.deadline_ms,'last_ms',s.last_ms,'grace',s.grace_left,
      'stable',s.stable_ms,'paused',s.paused+0,'deferred',s.cancel_after_pvp+0,
      'eligible',s.pay_on_cancel+0)),JSON_ARRAY()) INTO contracts
    FROM godogs_m5_escort e JOIN godogs_m5_slot s USING(contract_id)
    WHERE e.space_id=zone AND e.phase<3 AND s.stage<6
      AND (member_id=0 OR e.employer_id=member_id OR s.guard_id=member_id);
  SELECT JSON_OBJECT('id',hunt_id,'hunter',hunter,'actor_life',hunter_life,'life',beast_life,
      'stage',stage,'deadline',deadline_ms,'next_ms',next_ms,'prize',reward,'note',note)
    INTO hunt FROM godogs_bounty WHERE space_id=zone ORDER BY hunt_id DESC LIMIT 1;
  SET projection=JSON_OBJECT('escort',CAST(contracts AS JSON));
  IF hunt IS NOT NULL THEN SET projection=JSON_SET(projection,'$.bounty',CAST(hunt AS JSON)); END IF;
END//

-- 内部字段由 Scene 在装载时剥离，绝不向客户端发布他人合同或委托。
CREATE PROCEDURE IF NOT EXISTS godogs_scene_view(
  IN zone BIGINT UNSIGNED, IN member_id BIGINT UNSIGNED, INOUT reply JSON)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  DECLARE projection JSON;
  CALL godogs_scene_projection(zone,member_id,projection);
  SET reply=JSON_SET(reply,'$.scene_facts',CONCAT(JSON_UNQUOTE(JSON_EXTRACT(reply,'$.scene_facts')),
    ':w:',CAST(projection AS CHAR CHARACTER SET utf8mb4)));
END//

-- 只在接管的后台线程调用。先核对当前归属或真实交接目标，后读同一版本的已执行事实。
-- 在途记录仍由接收端负责执行，恢复请求稍后按原身份重试，不能先运行旧一代的世界。
CREATE PROCEDURE IF NOT EXISTS godogs_scene_recover(
  IN zone BIGINT UNSIGNED, IN worker VARCHAR(96), IN epoch_in BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE projection,creatures,result_now,unused,downed JSON;
  DECLARE at_ms,last_event BIGINT UNSIGNED DEFAULT 0;
  DECLARE why VARCHAR(96) CHARACTER SET utf8mb4 DEFAULT '';
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET TRANSACTION ISOLATION LEVEL REPEATABLE READ;
  START TRANSACTION WITH CONSISTENT SNAPSHOT;
  SET result_now=JSON_OBJECT('ok',0,'pending',0);
  recover_step: BEGIN
    IF zone NOT IN (101,102) OR epoch_in=0 OR worker='' OR NOT EXISTS(
      SELECT 1 FROM space_guard g WHERE g.space_id=zone AND (
        (g.owner_epoch=epoch_in AND g.worker_instance_id=worker) OR EXISTS(
          SELECT 1 FROM space_transfer t WHERE t.transfer_id=g.pending_transfer
            AND t.space_id=g.space_id AND t.target_instance=worker AND t.new_epoch=epoch_in
            AND t.source_instance=g.worker_instance_id AND t.old_epoch=g.owner_epoch
            AND t.state IN ('PREPARING','COPYING','FROZEN'))))
      THEN LEAVE recover_step; END IF;
    IF EXISTS(SELECT 1 FROM godogs_combat_inbox WHERE space_id=zone AND NOT applied AND category<>3)
      THEN SET result_now=JSON_OBJECT('ok',1,'pending',1); LEAVE recover_step; END IF;

    -- 新场或早期检查点没有兽群时，复用原来的出生配置，不推进任何时间或抽取。
    IF (SELECT COUNT(*) FROM godogs_beast WHERE space_id=zone)<4 THEN
      SET at_ms=CAST(UNIX_TIMESTAMP(SYSDATE(3))*1000 AS UNSIGNED),unused=JSON_OBJECT();
      CALL godogs_hunt(0,zone,0,-1,at_ms,
        JSON_OBJECT('world',1,'actors',JSON_ARRAY(),'hits',JSON_ARRAY(),'hunt',JSON_ARRAY()),
        JSON_OBJECT(),unused,why);
    END IF;
    CALL godogs_scene_projection(zone,0,projection);
    -- 入场时只核对尚有合同或委托的人物。登记与死亡回投交错时，死亡优先于离场。
    SELECT COALESCE(JSON_ARRAYAGG(m.person_id),JSON_ARRAY()) INTO downed
      FROM (SELECT boss AS person_id FROM JSON_TABLE(projection,'$.escort[*]'
              COLUMNS(boss BIGINT UNSIGNED PATH '$.boss')) employer
            UNION SELECT person_id FROM JSON_TABLE(projection,'$.escort[*]'
              COLUMNS(person_id BIGINT UNSIGNED PATH '$.guard')) guards WHERE person_id>0
            UNION SELECT hunter FROM godogs_bounty WHERE space_id=zone AND stage BETWEEN 1 AND 3) m
      JOIN godogs_m5_life l ON l.character_id=m.person_id WHERE l.hp=0;
    SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT('entity_id',beast_id,'life_id',life_id,'kind',kind,
        'hp',hp,'max_hp',max_hp,'hit_id',last_hit,'last_by',last_by,'next_ms',next_ms)),JSON_ARRAY())
      INTO creatures FROM godogs_beast WHERE space_id=zone;
    SELECT COALESCE(MAX(request_id) DIV 100,0) INTO last_event
      FROM godogs_world_event WHERE space_id=zone;
    SET result_now=JSON_SET(projection,'$.ok',1,'$.pending',0,
        '$.last_event_ms',last_event,'$.animals',CAST(creatures AS JSON),'$.downed',CAST(downed AS JSON));
  END;
  COMMIT;
  SELECT result_now;
END//

-- 每次复生以旧生命和场景为条件。自然精英落空也记录下一次机会，不在重放时再次抽取。
CREATE PROCEDURE IF NOT EXISTS godogs_scene_hunt(
  IN zone BIGINT UNSIGNED, IN at_ms BIGINT UNSIGNED, IN entry JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE creature,generation,ready_at BIGINT UNSIGNED;
  SET creature=JSON_EXTRACT(entry,'$.id'),generation=JSON_EXTRACT(entry,'$.life'),
      ready_at=COALESCE(JSON_EXTRACT(entry,'$.next_ms'),0);
  IF JSON_EXTRACT(entry,'$.spawn')=1 THEN
    UPDATE godogs_beast SET hp=max_hp,life_id=life_id+1,last_hit=0,last_by=0,next_ms=0
      WHERE space_id=zone AND beast_id=creature AND life_id=generation AND hp=0;
  ELSEIF JSON_EXTRACT(entry,'$.despawn')=1 THEN
    UPDATE godogs_beast SET hp=0,next_ms=0
      WHERE space_id=zone AND beast_id=creature AND life_id=generation AND hp>0 AND kind=3;
  ELSEIF ready_at>at_ms THEN
    UPDATE godogs_beast SET next_ms=ready_at
      WHERE space_id=zone AND beast_id=creature AND life_id=generation AND hp=0 AND kind=4;
  ELSE
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Unknown Godogs spawn decision';
  END IF;
  IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Godogs spawn generation changed'; END IF;
END//

-- 执行委托事实时仍核验原合同、双方生命代次和唯一支付号，现场判定的资格不随到账时间改变。
CREATE PROCEDURE IF NOT EXISTS godogs_scene_bounty(
  IN zone BIGINT UNSIGNED, IN decision_in JSON, IN versions JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE job_no,holder,actor_gen,beast_gen,ready_at,pay_ver BIGINT UNSIGNED;
  DECLARE before_stage,next_stage,prize INT DEFAULT 0;
  DECLARE payment_id CHAR(32) CHARACTER SET ascii;
  DECLARE message_in VARCHAR(96) CHARACTER SET utf8mb4;
  SET job_no=JSON_EXTRACT(decision_in,'$.id'),holder=JSON_EXTRACT(decision_in,'$.hunter'),
      actor_gen=JSON_EXTRACT(decision_in,'$.actor_life'),beast_gen=JSON_EXTRACT(decision_in,'$.life'),
      next_stage=JSON_EXTRACT(decision_in,'$.stage'),ready_at=JSON_EXTRACT(decision_in,'$.next_ms'),
      message_in=JSON_UNQUOTE(JSON_EXTRACT(decision_in,'$.note'));
  SELECT stage,reward INTO before_stage,prize FROM godogs_bounty
    WHERE hunt_id=job_no AND space_id=zone AND hunter=holder AND hunter_life=actor_gen FOR UPDATE;
  IF before_stage NOT BETWEEN 1 AND 3 OR next_stage NOT BETWEEN 2 AND 5 THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Godogs bounty changed';
  END IF;
  IF next_stage IN (2,3,4) AND NOT EXISTS(SELECT 1 FROM godogs_beast
      WHERE space_id=zone AND kind=3 AND life_id=beast_gen FOR SHARE) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Godogs bounty generation changed';
  END IF;
  IF next_stage=4 THEN
    IF JSON_EXTRACT(versions,CONCAT('$."',holder,'"')) IS NULL THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Godogs bounty payee unavailable';
    END IF;
    SELECT asset_version+1 INTO pay_ver FROM phase6_player.player_owner_guard
      WHERE character_id=holder FOR UPDATE;
    SET payment_id=REPLACE(UUID(),'-',''),message_in='精英已击败，赏金已到账';
    CALL godogs_m3_post(holder,payment_id,pay_ver,'REWARD','CURRENCY',1,prize);
    UPDATE phase6_player.player_owner_guard SET asset_version=pay_ver WHERE character_id=holder;
  END IF;
  UPDATE godogs_bounty SET stage=next_stage,beast_life=beast_gen,next_ms=ready_at,
      note=message_in,payment=payment_id WHERE hunt_id=job_no AND payment IS NULL;
END//

-- 同一次伤害的合同结果和掉落共同提交，沿用预存名额的支付终态，不以平台时间重算宽限。
CREATE PROCEDURE IF NOT EXISTS godogs_scene_apply(
  IN zone BIGINT UNSIGNED, IN at_ms BIGINT UNSIGNED, IN facts JSON, IN versions JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE entries,entry JSON;
  DECLARE idx,seat_idx,after_stage INT DEFAULT 0;
  DECLARE contract_no,boss_id,guard_no BIGINT UNSIGNED;
  DECLARE cause VARCHAR(96) CHARACTER SET utf8mb4;
  SET entries=JSON_EXTRACT(facts,'$.escort');
  WHILE idx<COALESCE(JSON_LENGTH(entries),0) DO
    SET entry=JSON_EXTRACT(entries,CONCAT('$[',idx,']')),idx=idx+1,
        contract_no=JSON_EXTRACT(entry,'$.id'),seat_idx=JSON_EXTRACT(entry,'$.seat'),
        boss_id=JSON_EXTRACT(entry,'$.boss'),guard_no=JSON_EXTRACT(entry,'$.guard'),
        after_stage=JSON_EXTRACT(entry,'$.stage'),cause=JSON_UNQUOTE(JSON_EXTRACT(entry,'$.reason'));
    -- 空位的暂停或退款可能先在现场发生，而接单已登记尚未回投。只允许同一雇主同一
    -- 席位的空位转待集合，暂停保留新护卫，退款仍归雇主。其余身份变化必须拒绝。
    IF NOT EXISTS(SELECT 1 FROM godogs_m5_escort e JOIN godogs_m5_slot s USING(contract_id)
        WHERE e.space_id=zone AND e.contract_id=contract_no AND e.employer_id=boss_id
          AND s.seat_no=seat_idx AND s.stage<6 AND (COALESCE(s.guard_id,0)=guard_no OR
            (guard_no=0 AND after_stage IN (0,7) AND s.stage=1 AND s.guard_id>0)) FOR UPDATE) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Godogs escort membership changed';
    END IF;
    IF after_stage IN (6,7) THEN
      CALL godogs_m5_settle(contract_no,seat_idx,after_stage=6,cause,at_ms,versions);
    ELSE
      IF after_stage IN (3,4) THEN
        UPDATE godogs_m5_escort SET phase=2,departed_ms=at_ms,deadline_ms=JSON_EXTRACT(entry,'$.deadline')
          WHERE contract_id=contract_no AND phase=1;
      END IF;
      UPDATE godogs_m5_slot SET stage=IF(guard_no=0 AND stage=1,1,after_stage),
          last_ms=GREATEST(last_ms,at_ms),reason=cause,
          deadline_ms=JSON_EXTRACT(entry,'$.deadline'),grace_left=JSON_EXTRACT(entry,'$.grace'),
          stable_ms=JSON_EXTRACT(entry,'$.stable'),paused=JSON_EXTRACT(entry,'$.paused'),
          cancel_after_pvp=JSON_EXTRACT(entry,'$.deferred'),pay_on_cancel=JSON_EXTRACT(entry,'$.eligible')
        WHERE contract_id=contract_no AND seat_no=seat_idx;
    END IF;
  END WHILE;
  IF JSON_EXTRACT(facts,'$.bounty.id') IS NOT NULL THEN
    CALL godogs_scene_bounty(zone,JSON_EXTRACT(facts,'$.bounty'),versions);
  END IF;
END//
DELIMITER ;
