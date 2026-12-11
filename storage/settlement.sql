-- 在已有集群守卫的世界分片安装出生身份、最终死亡、道具决定和向角色分片的持久事件。
SOURCE storage/asset_events.sql
SOURCE storage/tables/avatar_transfer.sql

CREATE TABLE IF NOT EXISTS entity_life (
  space_id BIGINT UNSIGNED NOT NULL, entity_id BIGINT UNSIGNED NOT NULL,
  generation BIGINT UNSIGNED NOT NULL,
  life_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  PRIMARY KEY(space_id,entity_id,generation)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS effect_activation (
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin PRIMARY KEY,
  character_id BIGINT UNSIGNED NOT NULL, space_id BIGINT UNSIGNED NOT NULL,
  generation BIGINT UNSIGNED NOT NULL, item_id BIGINT UNSIGNED NOT NULL,
  quantity BIGINT UNSIGNED NOT NULL, session_epoch BIGINT UNSIGNED NOT NULL, KEY pending_space(space_id,operation_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS world_asset_decision (
  decision_seq BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  life_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin UNIQUE,
  state ENUM('DEAD','APPLY_COMMITTED','CANCEL_COMMITTED') NOT NULL,
  space_id BIGINT UNSIGNED NOT NULL, entity_id BIGINT UNSIGNED NOT NULL,
  generation BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  item_id BIGINT UNSIGNED NOT NULL, quantity BIGINT UNSIGNED NOT NULL,
  health_after INT NOT NULL, KEY replay_space(space_id,decision_seq)
) ENGINE=InnoDB;

CREATE OR REPLACE VIEW asset_decision_result AS
 SELECT decision_seq,space_id,operation_id,life_id,JSON_OBJECT('code','committed',
   'state',state,'op',operation_id,'life',IFNULL(life_id,''),'entity',entity_id,
   'generation',generation,'who',character_id,'item',item_id,'quantity',quantity,
   'sequence',decision_seq,'health',health_after) AS reply FROM world_asset_decision;

CREATE OR REPLACE VIEW asset_effect_pending AS
 SELECT a.operation_id,a.space_id,JSON_OBJECT('code','committed','state','PENDING',
   'op',a.operation_id,'entity',a.character_id,'generation',a.generation,'who',a.character_id,
   'item',a.item_id,'quantity',a.quantity) AS reply FROM effect_activation a
 WHERE NOT EXISTS (SELECT 1 FROM world_asset_decision d WHERE d.operation_id=a.operation_id);

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_asset_world(IN command_kind VARCHAR(16), IN sid BIGINT UNSIGNED,
    IN instance_key VARCHAR(96), IN epoch_value BIGINT UNSIGNED, IN stable_id CHAR(32),
    IN entity_key BIGINT UNSIGNED, IN gen BIGINT UNSIGNED, IN recipient BIGINT UNSIGNED,
    IN item_key BIGINT UNSIGNED, IN units BIGINT UNSIGNED, IN result_hp INT,
    IN candidate_id CHAR(32), IN after_seq BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE holder VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE epoch_now,cid,real_gen,real_item,real_qty,origin_session BIGINT UNSIGNED;
  DECLARE vlife,old_id CHAR(32);
  DECLARE result_value JSON;
  DECLARE outcome VARCHAR(32);
  DECLARE token VARCHAR(32);
  DECLARE seq BIGINT UNSIGNED;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  work: BEGIN
    SELECT worker_instance_id,owner_epoch INTO holder,epoch_now FROM space_guard
      WHERE space_id=sid FOR UPDATE;
    IF holder IS NULL OR holder<>instance_key OR epoch_now<>epoch_value THEN
      SET result_value=JSON_OBJECT('code','stale'); LEAVE work;
    END IF;
    IF command_kind='REPLAY' THEN
      SELECT COALESCE(JSON_ARRAYAGG(reply),JSON_ARRAY()) INTO result_value
        FROM (SELECT JSON_SET(d.reply,'$.prior_visit',CAST(IF(EXISTS(
              SELECT 1 FROM effect_activation a JOIN avatar_transfer t ON t.character_id=a.character_id
              WHERE a.operation_id=d.operation_id AND t.source_space=sid AND t.session_epoch>=a.session_epoch
                AND t.state IN ('COMMITTED','ACTIVATED')),'true','false') AS JSON)) AS reply
              FROM asset_decision_result d WHERE d.space_id=sid AND d.decision_seq>after_seq
              ORDER BY d.decision_seq LIMIT 32) AS batch;
      LEAVE work;
    ELSEIF command_kind='PENDING' THEN
      SELECT COALESCE(JSON_ARRAYAGG(reply),JSON_ARRAY()) INTO result_value
        FROM (SELECT reply FROM asset_effect_pending WHERE space_id=sid ORDER BY operation_id LIMIT 32) AS batch;
      LEAVE work;
    ELSEIF command_kind IN ('BIRTH','DEATH') THEN
      SELECT life_id INTO vlife FROM entity_life WHERE space_id=sid
        AND entity_id=entity_key AND generation=gen;
      IF command_kind='BIRTH' THEN
        IF vlife IS NULL THEN
          INSERT INTO entity_life VALUES(sid,entity_key,gen,candidate_id);
          SET vlife=candidate_id;
        END IF;
        SELECT reply INTO result_value FROM asset_decision_result WHERE life_id=vlife;
        IF result_value IS NULL THEN SET result_value=JSON_OBJECT('code','committed','op',vlife,
          'life',vlife,'state','ALIVE','entity',entity_key,'generation',gen); END IF;
        LEAVE work;
      END IF;
      IF vlife IS NULL OR vlife<>stable_id OR
          (recipient=0 AND (item_key<>0 OR units<>0)) OR
          (recipient<>0 AND (item_key=0 OR units=0)) THEN
        SET result_value=JSON_OBJECT('code','rejected'); LEAVE work;
      END IF;
      SELECT operation_id,reply INTO old_id,result_value FROM asset_decision_result WHERE life_id=vlife;
      IF old_id IS NOT NULL THEN
        IF NOT EXISTS(SELECT 1 FROM world_asset_decision WHERE operation_id=old_id AND
            character_id=recipient AND item_id=item_key AND quantity=units) THEN
          SET result_value=JSON_OBJECT('code','conflict'); END IF;
        LEAVE work;
      END IF;
      SET old_id=candidate_id,cid=recipient,real_gen=gen,real_item=item_key,
          real_qty=units,outcome='DEAD',token='death_reward';
    ELSE
      SELECT reply INTO result_value FROM asset_decision_result WHERE operation_id=stable_id AND space_id=sid;
      IF result_value IS NOT NULL THEN LEAVE work; END IF;
      SELECT character_id,generation,item_id,quantity,session_epoch INTO cid,real_gen,real_item,real_qty,origin_session
        FROM effect_activation WHERE operation_id=stable_id AND space_id=sid;
      IF cid IS NULL THEN SET result_value=JSON_OBJECT('code','not_found'); LEAVE work; END IF;
      IF command_kind='QUERY' THEN
        SELECT reply INTO result_value FROM asset_effect_pending WHERE operation_id=stable_id;
        LEAVE work;
      END IF;
      IF command_kind NOT IN ('APPLY','CANCEL') OR result_hp<0 THEN
        SET result_value=JSON_OBJECT('code','rejected'); LEAVE work;
      END IF;
      -- 同一角色回到原图时仍是同一实体。扣除时的会话若已迁出，旧效果只能补偿。
      IF command_kind='APPLY' AND EXISTS (SELECT 1 FROM avatar_transfer
          WHERE character_id=cid AND source_space=sid AND session_epoch>=origin_session
          AND state IN ('COMMITTED','ACTIVATED')) THEN
        SET command_kind='CANCEL',result_hp=0;
      END IF;
      SET old_id=stable_id,entity_key=cid,
          outcome=IF(command_kind='APPLY','APPLY_COMMITTED','CANCEL_COMMITTED'),
          token=IF(command_kind='APPLY','use_applied','use_cancelled');
    END IF;
    INSERT INTO world_asset_decision(operation_id,life_id,state,space_id,entity_id,
      generation,character_id,item_id,quantity,health_after)
      VALUES(old_id,vlife,outcome,sid,entity_key,real_gen,cid,real_item,real_qty,result_hp);
    SET seq=LAST_INSERT_ID();
    IF outcome<>'DEAD' OR cid<>0 THEN
      INSERT INTO asset_outbox(event_id,event_type,destination,character_id,operation_id,
        aggregate_version,payload) VALUES(CONCAT(token,':',old_id),token,'PLAYER',cid,old_id,seq,
        JSON_OBJECT('item',real_item,'quantity',real_qty,'generation',real_gen,'space',sid));
    END IF;
    SELECT reply INTO result_value FROM asset_decision_result WHERE operation_id=old_id;
  END;
  COMMIT;
  SELECT result_value;
END//
DELIMITER ;

DELIMITER //
-- 世界域仅登记已持久的角色扣除事实，效果终态仍由所属 Space 的写权单独提交。
CREATE PROCEDURE IF NOT EXISTS pop_asset_activate_event(IN evt JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE eid VARCHAR(80); DECLARE stable_id CHAR(32);
  DECLARE who,sid,gen,ikey,amount,origin_session BIGINT UNSIGNED;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET eid=evt->>'$.id',stable_id=evt->>'$.op',who=evt->>'$.who',sid=evt->>'$.payload.space',
      gen=evt->>'$.payload.generation',ikey=evt->>'$.payload.item',amount=evt->>'$.payload.quantity',
      origin_session=evt->>'$.payload.session';
  IF evt->>'$.type'<>'use_deducted' OR NOT who OR NOT sid OR NOT gen OR NOT ikey OR NOT amount OR IFNULL(origin_session,0)=0 THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid activation';
  END IF;
  START TRANSACTION;
  INSERT INTO effect_activation VALUES(stable_id,who,sid,gen,ikey,amount,origin_session)
    ON DUPLICATE KEY UPDATE operation_id=stable_id;
  IF NOT EXISTS(SELECT 1 FROM effect_activation WHERE operation_id=stable_id
        AND character_id=who AND space_id=sid AND generation=gen AND item_id=ikey AND quantity=amount AND session_epoch=origin_session) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='activation identity conflict';
  END IF;
  INSERT INTO asset_inbox(event_id,operation_id) VALUES(eid,stable_id)
    ON DUPLICATE KEY UPDATE event_id=eid;
  COMMIT;
  SELECT 1;
END//
DELIMITER ;
