-- 同一开发实例中的整车共同决定。原编号请求只读取第一次结论。
-- 临时库只在 M3.1 副本中加载这一套资产与实物过程，旧 M2 保持独立。
USE phase6_player;
SOURCE storage/assets.sql
USE pop_world;
SOURCE storage/procedures/godogs_trade.sql

CREATE TABLE IF NOT EXISTS godogs_trip (
  trip_id BIGINT UNSIGNED PRIMARY KEY,
  source_id BIGINT UNSIGNED NOT NULL,
  target_id BIGINT UNSIGNED NOT NULL,
  vehicle_id BIGINT UNSIGNED NOT NULL,
  cargo_id BIGINT UNSIGNED NOT NULL,
  control_version BIGINT UNSIGNED NOT NULL,
  seats JSON NOT NULL,
  px FLOAT NOT NULL, py FLOAT NOT NULL, pz FLOAT NOT NULL,
  decision ENUM('COMMITTED','REJECTED') NOT NULL,
  cargo_version BIGINT UNSIGNED NOT NULL, cargo_kg DECIMAL(8,1) NOT NULL,
  cargo_ore INT NOT NULL, cargo_boxes INT NOT NULL,
  cargo_owner BIGINT UNSIGNED NOT NULL, door_locked BOOLEAN NOT NULL,
  cargo_manifest JSON NOT NULL,
  decided_at TIMESTAMP(3) DEFAULT CURRENT_TIMESTAMP(3)
) ENGINE=InnoDB;

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS godogs_truck(
  IN xid BIGINT UNSIGNED, IN src BIGINT UNSIGNED, IN dst BIGINT UNSIGNED,
  IN worker VARCHAR(96), IN src_epoch BIGINT UNSIGNED, IN dst_epoch BIGINT UNSIGNED,
  IN truck BIGINT UNSIGNED, IN cargo BIGINT UNSIGNED, IN permit BIGINT UNSIGNED,
  IN members JSON, IN px FLOAT, IN py FLOAT, IN pz FLOAT,
  IN frozen_version BIGINT UNSIGNED, IN frozen_kg INT) -- 最后一项由 M3.1 按半公斤整数传递。
SQL SECURITY INVOKER
BEGIN
  DECLARE n, capacity, matched, occupied_count INT DEFAULT 0;
  DECLARE answer INT DEFAULT 0;
  DECLARE car_space,car_owner,car_version BIGINT UNSIGNED DEFAULT 0;
  DECLARE car_locked BOOLEAN DEFAULT FALSE;
  DECLARE payload_half,boxes,units INT DEFAULT 0;
  DECLARE manifest JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  work: BEGIN
    IF EXISTS(SELECT 1 FROM godogs_trip WHERE trip_id=xid FOR UPDATE) THEN
      SELECT decision='COMMITTED' AND source_id=src AND target_id=dst
        AND vehicle_id=truck AND cargo_id=cargo AND control_version=permit
        AND seats=members AND cargo_version=frozen_version AND cargo_kg*2=frozen_kg
        INTO answer FROM godogs_trip WHERE trip_id=xid;
      LEAVE work;
    END IF;
    SELECT COUNT(*) INTO matched FROM space_guard
      WHERE ((space_id=src AND owner_epoch=src_epoch) OR (space_id=dst AND owner_epoch=dst_epoch))
      AND worker_instance_id=worker AND pending_transfer IS NULL FOR UPDATE;
    SELECT seat_limit INTO capacity FROM admission_space WHERE space_id=dst FOR UPDATE;
    SELECT COUNT(*) INTO occupied_count FROM admission_seat
      WHERE space_id=dst AND (has_avatar OR state='RESERVED') FOR UPDATE;
    SELECT COUNT(*) INTO n FROM JSON_TABLE(members,'$[*]' COLUMNS(
      who BIGINT UNSIGNED PATH '$')) AS m WHERE who>0;
    -- 先锁在途席位，再锁车仓。车、乘员、箱具引用的实际现场只有一次切换。
    IF matched=2 AND n>0 AND n+occupied_count<=capacity AND JSON_LENGTH(members)=4 THEN
      SELECT COUNT(*) INTO matched FROM admission_seat s
        JOIN admission_grant a ON a.character_id=s.character_id AND a.space_id=dst
        WHERE s.space_id=src AND s.state='ACTIVE' AND s.has_avatar
        AND s.worker_instance_id=worker AND s.owner_epoch=src_epoch
        AND JSON_CONTAINS(members,CAST(s.character_id AS JSON))
        AND NOT EXISTS(SELECT 1 FROM godogs_disconnect WHERE character_id=s.character_id)
        AND NOT EXISTS(SELECT 1 FROM avatar_transfer WHERE active_character=s.character_id)
        FOR UPDATE;
    ELSE
      SET matched=0;
    END IF;
    SELECT space_id,owner_id,cargo_version,door_locked
      INTO car_space,car_owner,car_version,car_locked
      FROM godogs_m3_vehicle WHERE vehicle_id=truck AND cargo_id=cargo FOR UPDATE;
    SELECT COUNT(*),COALESCE(SUM(b.ore),0),COALESCE(SUM(b.mass),0),
           COALESCE(JSON_ARRAYAGG(JSON_OBJECT('box_id',b.box_id,'owner_id',b.owner_id,
                                              'ore',b.ore,'contents',b.contents,'mass_half',b.mass)),JSON_ARRAY())
      INTO boxes,units,payload_half,manifest
      FROM godogs_m3_payload b
      WHERE b.cargo_id=cargo;
    IF matched=n AND n>0 AND car_owner>0 AND src<>dst AND car_space=src
      AND car_version=frozen_version AND payload_half=frozen_kg THEN
        UPDATE godogs_m3_vehicle SET space_id=dst WHERE vehicle_id=truck;
        UPDATE admission_seat s SET space_id=dst, avatar_owner_epoch=avatar_owner_epoch+1,
          owner_epoch=dst_epoch, published_tick=0, spawn_x=px,spawn_y=py,spawn_z=pz
          WHERE s.space_id=src AND JSON_CONTAINS(members,CAST(s.character_id AS JSON));
        SET answer=1;
    END IF;
    INSERT INTO godogs_trip(trip_id,source_id,target_id,vehicle_id,cargo_id,
        control_version,seats,px,py,pz,decision,cargo_version,cargo_kg,cargo_ore,
        cargo_boxes,cargo_owner,door_locked,cargo_manifest)
      VALUES(xid,src,dst,truck,cargo,permit,members,px,py,pz,IF(answer,'COMMITTED','REJECTED'),
        car_version,payload_half/2,units,boxes,car_owner,car_locked,manifest);
  END;
  COMMIT;
  SELECT answer;
END//
DELIMITER ;
