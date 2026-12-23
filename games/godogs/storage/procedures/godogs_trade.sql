-- 战斗专项。单实例内角色总账、实物、遗物、护送、车权、现场货单与原单共用事务。
-- 质量按半公斤整数存放。旧服独立，当前文件只为战斗专项新实例建表。
-- 战斗只应用 Scene 已裁定的结果。业务线程重放可靠日志，普通交易沿用 Player 的事务。
SET NAMES utf8mb4;

-- 开发服试玩参数。掉落概率按万分比，矿区和工具倍率按千分比。
CREATE TABLE IF NOT EXISTS godogs_m3_rules (
  route_id INT PRIMARY KEY, start_money INT NOT NULL, truck_price INT NOT NULL,
  bag_max_kg INT NOT NULL, bag_max_slots INT NOT NULL, box_mass INT NOT NULL,
  box_max_half INT NOT NULL, cargo_max_kg INT NOT NULL, cargo_max_boxes INT NOT NULL,
  mine_max INT NOT NULL, refill_seconds INT NOT NULL,
  silver_bp INT NOT NULL, gold_bp INT NOT NULL, gem_bp INT NOT NULL,
  CHECK(start_money>truck_price AND truck_price>0),
  CHECK(bag_max_kg>0 AND bag_max_slots>0 AND box_mass>0 AND box_max_half>box_mass),
  CHECK(cargo_max_boxes>0 AND cargo_max_kg>0 AND mine_max>0 AND refill_seconds BETWEEN 1 AND 86400),
  CHECK(silver_bp BETWEEN 0 AND 10000 AND gold_bp BETWEEN 0 AND 10000 AND gem_bp BETWEEN 0 AND 10000)
) ENGINE=InnoDB;
INSERT INTO godogs_m3_rules VALUES(1,1500,1000,62,8,4,100,200,4,48,60,200,50,10)
  ON DUPLICATE KEY UPDATE route_id=1;

-- 下标与四项协议数组一致。铜、银、金、天然宝石。
CREATE TABLE IF NOT EXISTS godogs_m3_material (
  kind INT PRIMARY KEY, mass INT NOT NULL, stack_size INT NOT NULL,
  CHECK(kind IN (0,1,2,3,6,7,8) AND mass>0 AND stack_size>0)
) ENGINE=InnoDB;
INSERT INTO godogs_m3_material VALUES(0,16,4),(1,2,20),(2,2,20),(3,1,20),
  -- 6、7、8 与遗物操作一致，在同一个随身库存中叠放。矿物四项协议保持不变。
  (6,1,40),(7,1,8),(8,1,20)
  ON DUPLICATE KEY UPDATE kind=kind;

-- 每个价目版本同时发布全部品类。
CREATE TABLE IF NOT EXISTS godogs_m3_price (
  price_version BIGINT UNSIGNED PRIMARY KEY, since_ms BIGINT UNSIGNED NOT NULL UNIQUE,
  unit_price INT NOT NULL, silver_price INT NOT NULL, gold_price INT NOT NULL, gem_price INT NOT NULL,
  CHECK(price_version>0 AND unit_price>0 AND silver_price>0 AND gold_price>0 AND gem_price>0)
) ENGINE=InnoDB;
INSERT INTO godogs_m3_price VALUES
  (1,CAST(UNIX_TIMESTAMP(NOW(3))*1000 AS UNSIGNED),30,150,500,1500)
  ON DUPLICATE KEY UPDATE price_version=price_version;

-- 仅扣铜矿主产物。额外掉落独立判定。
CREATE TABLE IF NOT EXISTS godogs_m3_mine (
  space_id BIGINT UNSIGNED PRIMARY KEY, remaining INT NOT NULL,
  refill_ms BIGINT UNSIGNED NOT NULL DEFAULT 0, area_factor INT NOT NULL DEFAULT 1000,
  CHECK(remaining>=0 AND area_factor BETWEEN 0 AND 10000)
) ENGINE=InnoDB;
INSERT INTO godogs_m3_mine(space_id,remaining)
  SELECT s.id,r.mine_max FROM (SELECT 101 AS id UNION ALL SELECT 102) s
    CROSS JOIN godogs_m3_rules r WHERE r.route_id=1
  ON DUPLICATE KEY UPDATE space_id=s.id;

-- 槽位定义与准入规则均为全服配置。槽本身不保存持有人或装备的第二份位置。
CREATE TABLE IF NOT EXISTS godogs_m3_slot (
  slot_no INT PRIMARY KEY, slot_key VARCHAR(16) CHARACTER SET ascii NOT NULL UNIQUE,
  is_open BOOLEAN NOT NULL DEFAULT FALSE, can_draw BOOLEAN NOT NULL DEFAULT FALSE,
  CHECK(slot_no>0 AND is_open IN (0,1) AND can_draw IN (0,1))
) ENGINE=InnoDB;
INSERT INTO godogs_m3_slot(slot_no,slot_key,is_open,can_draw) VALUES
  (1,'QUICK_1',1,1),(2,'QUICK_2',1,1),
  (3,'HEAD',0,0),(4,'BODY',1,0),(5,'HANDS',0,0),
  (6,'LEGS',0,0),(7,'FEET',0,0),(8,'BACKPACK',0,0)
  ON DUPLICATE KEY UPDATE slot_no=slot_no;

-- 每种装备关联角色总账中的一种实物。装备不走工作工具的损耗，开采周期和产量均为零。
CREATE TABLE IF NOT EXISTS godogs_m3_spec (
  kind INT PRIMARY KEY, cost INT NOT NULL, base_hp INT NOT NULL, weight_half INT NOT NULL,
  swing_ms INT NOT NULL, yield_count INT NOT NULL, fee INT NOT NULL,
  repair_limit INT NOT NULL, hp_loss INT NOT NULL, tool_factor INT NOT NULL,
  asset_id INT NOT NULL UNIQUE,
  CHECK(kind>0 AND asset_id>0 AND cost>=0 AND base_hp>0 AND weight_half>0),
  CHECK(((kind<=3 AND swing_ms>0 AND yield_count>0) OR
    (kind>3 AND swing_ms=0 AND yield_count=0)) AND fee>=0 AND repair_limit>=0),
  CHECK(hp_loss>0 AND base_hp>repair_limit*hp_loss AND tool_factor BETWEEN 0 AND 10000)
) ENGINE=InnoDB;
INSERT INTO godogs_m3_spec VALUES
  (1,0,100,4,800,1,25,2,20,1000,3101),
  (2,150,200,6,800,1,50,2,40,1200,3112),
  (3,400,300,12,1200,2,100,2,60,1600,3113),
  (4,100,1,4,0,0,0,0,1,0,3204),(5,130,1,6,0,0,0,0,1,0,3205),
  (6,140,1,8,0,0,0,0,1,0,3206),(7,140,1,6,0,0,0,0,1,0,3207),
  (8,180,1,8,0,0,0,0,1,0,3208),(9,190,1,8,0,0,0,0,1,0,3209),
  (10,160,1,8,0,0,0,0,1,0,3210),(11,90,1,6,0,0,0,0,1,0,3211),
  (12,170,1,14,0,0,0,0,1,0,3212)
  ON DUPLICATE KEY UPDATE kind=kind;

CREATE TABLE IF NOT EXISTS godogs_m3_slot_rule (
  kind INT NOT NULL, slot_no INT NOT NULL,
  PRIMARY KEY(kind,slot_no),
  FOREIGN KEY(kind) REFERENCES godogs_m3_spec(kind),
  FOREIGN KEY(slot_no) REFERENCES godogs_m3_slot(slot_no)
) ENGINE=InnoDB;
INSERT INTO godogs_m3_slot_rule(kind,slot_no) VALUES
  (1,1),(1,2),(2,1),(2,2),(3,1),(3,2),
  (4,1),(4,2),(5,1),(5,2),(6,1),(6,2),(7,1),(7,2),(8,1),(8,2),
  (9,1),(9,2),(10,1),(10,2),(11,4),(12,4)
  ON DUPLICATE KEY UPDATE kind=kind;

-- 商店预览、个人实例和实际作业读取相同的最终掉率。
CREATE OR REPLACE VIEW godogs_m3_catalog AS
  SELECT d.space_id,p.*,
    CASE p.kind WHEN 7 THEN 8 WHEN 8 THEN 16 WHEN 9 THEN 4 WHEN 10 THEN 6 ELSE 0 END AS capacity,
    LEAST(10000,ROUND(s.silver_bp*d.area_factor*p.tool_factor/1000000)) AS silver_bp,
    LEAST(10000,ROUND(s.gold_bp*d.area_factor*p.tool_factor/1000000)) AS gold_bp,
    LEAST(10000,ROUND(s.gem_bp*d.area_factor*p.tool_factor/1000000)) AS gem_bp
  FROM godogs_m3_mine d CROSS JOIN godogs_m3_spec p JOIN godogs_m3_rules s ON s.route_id=1;

-- 开发场的唯一车位。未提车时归属已成立，但车辆尚无现场。
CREATE TABLE IF NOT EXISTS godogs_m3_vehicle (
  vehicle_id BIGINT UNSIGNED PRIMARY KEY,
  cargo_id BIGINT UNSIGNED NOT NULL UNIQUE,
  owner_id BIGINT UNSIGNED NOT NULL DEFAULT 0,
  space_id BIGINT UNSIGNED NOT NULL DEFAULT 0,
  cargo_version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  door_locked BOOLEAN NOT NULL DEFAULT FALSE,
  CHECK(owner_id>0 OR space_id=0)
) ENGINE=InnoDB;
INSERT INTO godogs_m3_vehicle(vehicle_id,cargo_id) VALUES(701,801)
  ON DUPLICATE KEY UPDATE vehicle_id=701;

-- 主动使用只指向可拿出的快捷槽。0 表示已收起，未开启的穿戴槽不在协议中。
CREATE TABLE IF NOT EXISTS godogs_m3_bag (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  grant_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  claimed BOOLEAN NOT NULL DEFAULT FALSE, active_slot INT NOT NULL DEFAULT 0,
  CHECK(active_slot BETWEEN 0 AND 2)
) ENGINE=InnoDB;

-- 未报废、未遗留且未装备的工具在背包。遗物保留实例号、原耐久和修理次数。
CREATE TABLE IF NOT EXISTS godogs_m3_tool (
  tool_id BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  owner_id BIGINT UNSIGNED NOT NULL, kind INT NOT NULL, slot_no INT NULL,
  durability INT NOT NULL, max_durability INT NOT NULL,
  loaded INT NOT NULL DEFAULT 0, CHECK(loaded>=0 AND (loaded=0 OR kind BETWEEN 7 AND 10)),
  repairs INT NOT NULL DEFAULT 0, retired BOOLEAN NOT NULL DEFAULT FALSE,
  relic_id BIGINT UNSIGNED NULL,
  KEY lost_gear(relic_id),
  UNIQUE(owner_id,slot_no),
  FOREIGN KEY(owner_id) REFERENCES godogs_m3_bag(character_id),
  FOREIGN KEY(kind) REFERENCES godogs_m3_spec(kind),
  FOREIGN KEY(kind,slot_no) REFERENCES godogs_m3_slot_rule(kind,slot_no),
  CHECK(durability BETWEEN 0 AND max_durability AND max_durability>0 AND repairs>=0),
  CHECK(NOT retired OR (slot_no IS NULL AND durability=0)),
  CHECK(relic_id IS NULL OR (NOT retired AND slot_no IS NULL))
) ENGINE=InnoDB;

-- 矿石按品类和父容器计数，随身散矿使用 box_id=0。周转箱移位不复制矿石。
CREATE TABLE IF NOT EXISTS godogs_m3_box (
  box_id BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  owner_id BIGINT UNSIGNED NOT NULL,
  cargo_id BIGINT UNSIGNED NULL,
  loaded_version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  in_use BOOLEAN NOT NULL DEFAULT TRUE,
  -- 遗物存放位只承接原生命的随身实物，不占手持位，也不能拿去装车、挂牌。
  relic_id BIGINT UNSIGNED NULL,
  relic_hand BOOLEAN NOT NULL DEFAULT FALSE,
  ground_space BIGINT UNSIGNED NULL,
  ground_site INT NULL,
  stock_version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  placed_version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  marker_version BIGINT UNSIGNED NOT NULL DEFAULT 0,
  updated_ms BIGINT UNSIGNED NOT NULL DEFAULT 0,
  opened BOOLEAN NOT NULL DEFAULT FALSE,
  last_close INT NOT NULL DEFAULT 0,
  held_by BIGINT UNSIGNED AS
    (IF(cargo_id IS NULL AND ground_space IS NULL AND relic_id IS NULL AND in_use,owner_id,NULL)) STORED,
  UNIQUE(ground_space,ground_site),
  UNIQUE(relic_id,relic_hand),
  UNIQUE(held_by), KEY cargo_stack(cargo_id,loaded_version), KEY empty_box(owner_id,in_use),
  FOREIGN KEY(owner_id) REFERENCES godogs_m3_bag(character_id),
  FOREIGN KEY(cargo_id) REFERENCES godogs_m3_vehicle(cargo_id),
  CHECK(in_use OR cargo_id IS NULL),
  CHECK(relic_id IS NULL OR (in_use AND ground_space IS NULL AND cargo_id IS NULL)),
  CHECK(NOT relic_hand OR relic_id IS NOT NULL),
  CHECK((ground_space IS NULL AND ground_site IS NULL AND NOT opened AND marker_version=0)
    OR (ground_space IS NOT NULL AND ground_site IS NOT NULL AND ground_site>0
        AND in_use AND cargo_id IS NULL AND placed_version>0)),
  CHECK(NOT opened OR marker_version=0)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS godogs_m3_stock (
  owner_id BIGINT UNSIGNED NOT NULL,
  box_id BIGINT UNSIGNED NOT NULL,
  kind INT NOT NULL, units INT NOT NULL,
  PRIMARY KEY(owner_id,box_id,kind),
  FOREIGN KEY(owner_id) REFERENCES godogs_m3_bag(character_id),
  FOREIGN KEY(kind) REFERENCES godogs_m3_material(kind),
  CHECK(units>=0)
) ENGINE=InnoDB;

-- 一箱同一品类最多一条在售行。这里只标记可售份额，实物一直在原箱库存。
-- 终止时移除在售行，挂牌、改价、撤销、部分售出和取货历史由原单保存。
CREATE TABLE IF NOT EXISTS godogs_m4_offer (
  box_id BIGINT UNSIGNED NOT NULL, kind INT NOT NULL,
  available INT NOT NULL, unit_price INT NOT NULL,
  line_version BIGINT UNSIGNED NOT NULL, changed_ms BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(box_id,kind),
  FOREIGN KEY(box_id) REFERENCES godogs_m3_box(box_id),
  FOREIGN KEY(kind) REFERENCES godogs_m3_material(kind),
  CHECK(available>0 AND unit_price>0 AND line_version>0)
) ENGINE=InnoDB;

-- 按箱汇总实物重量，供装卸、查询及交接共用。质量单位均为 0.5 kg。
CREATE OR REPLACE VIEW godogs_m3_payload AS
  SELECT b.box_id,b.owner_id,b.cargo_id,b.loaded_version,
    SUM(s.units) AS ore, SUM(s.units*m.mass)+MAX(r.box_mass) AS mass,
    JSON_OBJECTAGG(CAST(s.kind AS CHAR),s.units) AS contents
  FROM godogs_m3_box b
    JOIN godogs_m3_stock s ON s.owner_id=b.owner_id AND s.box_id=b.box_id
    JOIN godogs_m3_material m ON m.kind=s.kind
    JOIN godogs_m3_rules r ON r.route_id=1
  WHERE b.in_use AND s.units>0
  GROUP BY b.box_id,b.owner_id,b.cargo_id,b.loaded_version;

-- 空间决定命中资格。生命、死亡、物品去向与合同共用一个持久决定。
CREATE TABLE IF NOT EXISTS godogs_m5_life (
  character_id BIGINT UNSIGNED PRIMARY KEY,
  life_id BIGINT UNSIGNED NOT NULL DEFAULT 1,
  -- 兼容旧投影的存活标志。零为本生命已结束，100 为存活起始值，当前血量仅在 Scene。
  hp INT NOT NULL DEFAULT 100,
  last_attacker BIGINT UNSIGNED NOT NULL DEFAULT 0,
  last_hit BIGINT UNSIGNED NOT NULL DEFAULT 0,
  -- 最近一次死亡、复活或治疗的服务端毫秒数，本生命累计消耗恢复品产生的有效增量。
  hit_ms BIGINT UNSIGNED NOT NULL DEFAULT 0,
  healed_total BIGINT UNSIGNED NOT NULL DEFAULT 0,
  CHECK(hp IN (0,100))
) ENGINE=InnoDB;

-- 只跟角色走。每类每两秒最多记一次，防御和范围接触使用同一上限。
CREATE TABLE IF NOT EXISTS godogs_combat_mastery (
  character_id BIGINT UNSIGNED NOT NULL,
  family INT NOT NULL, score INT NOT NULL, last_ms BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(character_id,family), CHECK(family BETWEEN 4 AND 7 AND score BETWEEN 1 AND 100)
) ENGINE=InnoDB;

-- 每张合同独立保留签约时的价格、终点和判定参数。单个名额只能结算一次。
CREATE TABLE IF NOT EXISTS godogs_m5_escort (
  contract_id BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  employer_id BIGINT UNSIGNED NOT NULL, space_id BIGINT UNSIGNED NOT NULL,
  phase INT NOT NULL DEFAULT 1, site_id INT NOT NULL, fee INT NOT NULL, seats INT NOT NULL,
  start_x INT NOT NULL, start_z INT NOT NULL, goal_x INT NOT NULL, goal_z INT NOT NULL,
  created_ms BIGINT UNSIGNED NOT NULL, deadline_ms BIGINT UNSIGNED NOT NULL,
  departed_ms BIGINT UNSIGNED NOT NULL DEFAULT 0, term_ms INT NOT NULL DEFAULT 900000,
  grace_ms INT NOT NULL DEFAULT 30000, restore_ms INT NOT NULL DEFAULT 5000,
  far_cm INT NOT NULL DEFAULT 3500, near_cm INT NOT NULL DEFAULT 2200,
  circle_cm INT NOT NULL DEFAULT 1000, terms INT NOT NULL DEFAULT 1,
  KEY active_trip(space_id,phase), KEY my_trip(employer_id,phase),
  CHECK(fee>0 AND seats BETWEEN 1 AND 2 AND phase BETWEEN 1 AND 3)
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS godogs_m5_slot (
  contract_id BIGINT UNSIGNED NOT NULL, seat_no INT NOT NULL,
  guard_id BIGINT UNSIGNED NULL, stage INT NOT NULL DEFAULT 0,
  deadline_ms BIGINT UNSIGNED NOT NULL, last_ms BIGINT UNSIGNED NOT NULL,
  grace_left INT NOT NULL, stable_ms INT NOT NULL DEFAULT 0, paused BOOLEAN NOT NULL DEFAULT FALSE,
  cancel_after_pvp BOOLEAN NOT NULL DEFAULT FALSE, pay_on_cancel BOOLEAN NOT NULL DEFAULT FALSE,
  reason VARCHAR(96) CHARACTER SET utf8mb4 NOT NULL DEFAULT '',
  settled_ms BIGINT UNSIGNED NOT NULL DEFAULT 0,
  payment_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NULL UNIQUE,
  PRIMARY KEY(contract_id,seat_no), UNIQUE(contract_id,guard_id),
  KEY guard_lookup(guard_id,stage), FOREIGN KEY(contract_id) REFERENCES godogs_m5_escort(contract_id),
  CHECK(stage IN (0,1,2,3,4,6,7))
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS godogs_m5_cash (
  seq BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT, contract_id BIGINT UNSIGNED NOT NULL,
  who_id BIGINT UNSIGNED NOT NULL, other_id BIGINT UNSIGNED NOT NULL,
  delta INT NOT NULL, at_ms BIGINT UNSIGNED NOT NULL,
  reason VARCHAR(96) CHARACTER SET utf8mb4 NOT NULL,
  request_id BIGINT UNSIGNED NOT NULL, operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  KEY recent_receipts(who_id,seq)
) ENGINE=InnoDB;

-- 每次死亡只有一份初始清单。实时余量仍使用 stock 和 tool 中的唯一实物。
CREATE TABLE IF NOT EXISTS godogs_m5_relic (
  relic_id BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  victim_id BIGINT UNSIGNED NOT NULL, life_id BIGINT UNSIGNED NOT NULL,
  attacker_id BIGINT UNSIGNED NOT NULL, space_id BIGINT UNSIGNED NOT NULL,
  x_cm INT NOT NULL, z_cm INT NOT NULL, dropped_ms BIGINT UNSIGNED NOT NULL,
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  initial_items JSON NOT NULL, initial_tools JSON NOT NULL, initial_hand JSON NOT NULL,
  initial_box BIGINT UNSIGNED NOT NULL,
  relic_version BIGINT UNSIGNED NOT NULL DEFAULT 1,
  emptied BOOLEAN NOT NULL DEFAULT FALSE,
  UNIQUE(victim_id,life_id), KEY nearby_relic(space_id,emptied,relic_id)
) ENGINE=InnoDB;

-- 请求号按角色隔离。所有写请求均保存决定，包括明确拒绝和提交时的余额。
CREATE TABLE IF NOT EXISTS godogs_m3_order (
  seq BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  character_id BIGINT UNSIGNED NOT NULL, request_id BIGINT UNSIGNED NOT NULL,
  operation_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  space_id BIGINT UNSIGNED NOT NULL, session_epoch BIGINT UNSIGNED NOT NULL,
  action_id INT NOT NULL, requested_qty INT NOT NULL, preview_version BIGINT UNSIGNED NOT NULL,
  requested_tool BIGINT UNSIGNED NOT NULL, requested_slot INT NOT NULL, requested_items JSON NOT NULL,
  affected_tool BIGINT UNSIGNED NOT NULL, receipt_items JSON NOT NULL, receipt_prices JSON NOT NULL,
  applied BOOLEAN NOT NULL, reason VARCHAR(96) CHARACTER SET utf8mb4 NOT NULL,
  accepted_ms BIGINT UNSIGNED NOT NULL, price_version BIGINT UNSIGNED NOT NULL,
  since_ms BIGINT UNSIGNED NOT NULL, unit_price INT NOT NULL,
  actual_qty INT NOT NULL, amount INT NOT NULL, balance_after INT NOT NULL,
  cargo_version BIGINT UNSIGNED NOT NULL, box_id BIGINT UNSIGNED NOT NULL,
  market_request JSON NOT NULL,
  combat_result JSON NOT NULL,
  stall_owner BIGINT UNSIGNED NOT NULL DEFAULT 0,
  delivery_cargo BIGINT UNSIGNED NOT NULL DEFAULT 0,
  vehicle_owner BIGINT UNSIGNED NOT NULL DEFAULT 0,
  recipient BIGINT UNSIGNED NOT NULL DEFAULT 0,
  delivery_box BIGINT UNSIGNED NOT NULL DEFAULT 0,
  UNIQUE(character_id,request_id), KEY last_sale(character_id,applied,seq),
  KEY last_stall_change(stall_owner,applied,seq),
  KEY supply(price_version,action_id,applied,accepted_ms)
) ENGINE=InnoDB;

-- 野兽的独立结算不占用玩家请求号。回巢和同一步内的多名受击者共用一次提交。
CREATE TABLE IF NOT EXISTS godogs_world_event (
  space_id BIGINT UNSIGNED NOT NULL, request_id BIGINT UNSIGNED NOT NULL,
  accepted_ms BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(space_id,request_id)
) ENGINE=InnoDB;

DELIMITER //
-- 在已锁住的角色资产守卫下记一条总账。调用方提交版本，多个分录共用一次版本推进。
CREATE PROCEDURE IF NOT EXISTS godogs_m3_post(
  IN who BIGINT UNSIGNED, IN business CHAR(32), IN ver BIGINT UNSIGNED,
  IN effect_name VARCHAR(12), IN kind_name VARCHAR(12), IN item_key BIGINT UNSIGNED,
  IN change_qty BIGINT)
SQL SECURITY INVOKER
BEGIN
  DECLARE before_qty,after_qty BIGINT UNSIGNED DEFAULT 0;
  DECLARE held DECIMAL(65,0) DEFAULT 0;
  SELECT quantity INTO before_qty FROM phase6_player.asset_balance
    WHERE character_id=who AND asset_kind=kind_name AND asset_id=item_key FOR UPDATE;
  IF change_qty>0 THEN
    CALL phase6_player.pop_asset_capacity(who,kind_name,item_key,held);
  END IF;
  IF CAST(before_qty AS DECIMAL(65,0))+change_qty+held>18446744073709551615
    OR CAST(before_qty AS DECIMAL(65,0))+change_qty<0 THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3 asset balance out of range';
  END IF;
  SET after_qty=CAST(before_qty AS DECIMAL(65,0))+change_qty;
  INSERT INTO phase6_player.asset_balance VALUES(who,kind_name,item_key,after_qty)
    ON DUPLICATE KEY UPDATE quantity=after_qty;
  INSERT INTO phase6_player.asset_ledger VALUES
    (business,effect_name,who,kind_name,item_key,ver,before_qty,change_qty,after_qty);
END//

-- 同一角色下的背包与周转箱转移，在原事务内完成。货品编号固定指向同一类物品。
CREATE PROCEDURE IF NOT EXISTS godogs_m3_move(
  IN who BIGINT UNSIGNED, IN src BIGINT UNSIGNED, IN dst BIGINT UNSIGNED,
  IN mat INT, IN amount INT)
SQL SECURITY INVOKER
BEGIN
  UPDATE godogs_m3_stock SET units=units-amount
    WHERE owner_id=who AND box_id=src AND kind=mat AND units>=amount AND amount>0;
  IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 stock changed'; END IF;
  INSERT INTO godogs_m3_stock(owner_id,box_id,kind,units) VALUES(who,dst,mat,amount)
    ON DUPLICATE KEY UPDATE units=units+amount;
END//

-- 同类矿石优先从最近装入的箱子交付，余货待整笔扣减后统一回收空箱。
CREATE PROCEDURE IF NOT EXISTS godogs_m3_consume(
  IN who BIGINT UNSIGNED, IN cargo BIGINT UNSIGNED, IN mat INT, IN amount INT)
SQL SECURITY INVOKER
BEGIN
  DECLARE chosen BIGINT UNSIGNED;
  DECLARE take_qty INT;
  WHILE amount>0 DO
    SET chosen=NULL;
    IF cargo=0 THEN
      SET chosen=0,take_qty=amount;
    ELSE
      SELECT b.box_id,LEAST(amount,s.units) INTO chosen,take_qty
        FROM godogs_m3_box b JOIN godogs_m3_stock s
          ON s.owner_id=b.owner_id AND s.box_id=b.box_id
        WHERE b.cargo_id=cargo AND b.owner_id=who AND s.kind=mat AND s.units>0
        ORDER BY b.loaded_version DESC LIMIT 1 FOR UPDATE;
    END IF;
    UPDATE godogs_m3_stock SET units=units-take_qty WHERE
      owner_id=who AND box_id=chosen AND kind=mat AND units>=take_qty;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 sale stock changed'; END IF;
    SET amount=amount-take_qty;
  END WHILE;
END//



-- 位置可以是个人背包、一个指定周转箱或整车。只对指定所有人计算明细。
CREATE PROCEDURE IF NOT EXISTS godogs_m3_contents(
  IN who BIGINT UNSIGNED, IN one_box BIGINT UNSIGNED, IN cargo BIGINT UNSIGNED,
  OUT parts JSON, OUT total INT, OUT load_half INT, OUT slots_used INT)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SELECT JSON_ARRAY(COALESCE(SUM(IF(s.kind=0,s.units,0)),0),
                    COALESCE(SUM(IF(s.kind=1,s.units,0)),0),
                    COALESCE(SUM(IF(s.kind=2,s.units,0)),0),
                    COALESCE(SUM(IF(s.kind=3,s.units,0)),0)),
         COALESCE(SUM(IF(s.kind<4,s.units,0)),0), COALESCE(SUM(s.units*m.mass),0),
         COALESCE(SUM(CEIL(s.units/m.stack_size)),0)
    INTO parts,total,load_half,slots_used
    FROM godogs_m3_stock s JOIN godogs_m3_material m ON m.kind=s.kind
      LEFT JOIN godogs_m3_box b ON s.box_id=b.box_id AND s.owner_id=b.owner_id
    WHERE s.owner_id=who AND s.units>0 AND
      ((cargo=0 AND s.box_id=one_box) OR (cargo>0 AND b.cargo_id=cargo AND b.in_use));
END//

-- 获取包含背包外装备的携带重量。仅未装备的在用工具占背包格。
CREATE PROCEDURE IF NOT EXISTS godogs_m3_bag_state(
  IN who BIGINT UNSIGNED, OUT parts JSON, OUT total INT, OUT load_half INT, OUT slots_used INT)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  DECLARE gear_mass,gear_slots INT;
  CALL godogs_m3_contents(who,0,0,parts,total,load_half,slots_used);
  SELECT COALESCE(SUM(p.weight_half+t.loaded),0),COALESCE(SUM(t.slot_no IS NULL),0)
    INTO gear_mass,gear_slots FROM godogs_m3_tool t JOIN godogs_m3_spec p ON t.kind=p.kind
    WHERE t.owner_id=who AND NOT t.retired AND t.relic_id IS NULL;
  SET load_half=load_half+gear_mass,slots_used=slots_used+gear_slots;
END//

-- 在拆箱或采矿提交前逐类核对叠加后占用，避免给相同品类重复计格。
CREATE PROCEDURE IF NOT EXISTS godogs_m3_fits(
  IN who BIGINT UNSIGNED, IN additional JSON, IN mass_limit INT, IN slot_limit INT, OUT can_fit BOOLEAN)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  DECLARE gear_mass,gear_slots,ore_mass,ore_slots INT;
  SELECT COALESCE(SUM(p.weight_half+t.loaded),0),COALESCE(SUM(t.slot_no IS NULL),0)
    INTO gear_mass,gear_slots FROM godogs_m3_tool t JOIN godogs_m3_spec p ON t.kind=p.kind
    WHERE t.owner_id=who AND NOT t.retired AND t.relic_id IS NULL;
  SELECT SUM((COALESCE(s.units,0)+COALESCE(CAST(JSON_EXTRACT(additional,CONCAT('$[',m.kind,']')) AS SIGNED),0))*m.mass),
         SUM(CEIL((COALESCE(s.units,0)+COALESCE(CAST(JSON_EXTRACT(additional,CONCAT('$[',m.kind,']')) AS SIGNED),0))/m.stack_size))
    INTO ore_mass,ore_slots FROM godogs_m3_material m LEFT JOIN godogs_m3_stock s
      ON m.kind=s.kind AND s.owner_id=who AND s.box_id=0;
  SET can_fit=gear_mass+ore_mass<=mass_limit AND gear_slots+ore_slots<=slot_limit;
END//


-- 创建或复用一只空周转箱。车仓收货直接落到车仓，不能占用收货人的手持位。
CREATE PROCEDURE IF NOT EXISTS godogs_m4_crate(
  IN who BIGINT UNSIGNED, IN cargo BIGINT UNSIGNED, IN load_order BIGINT UNSIGNED,
  OUT chosen BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  SET chosen=0;
  SELECT box_id INTO chosen FROM godogs_m3_box WHERE owner_id=who AND NOT in_use
    ORDER BY box_id LIMIT 1 FOR UPDATE;
  IF chosen=0 THEN
    INSERT INTO godogs_m3_box(owner_id,cargo_id,loaded_version) VALUES(who,cargo,load_order);
    SET chosen=LAST_INSERT_ID();
  ELSE
    UPDATE godogs_m3_box SET in_use=TRUE,cargo_id=cargo,loaded_version=load_order
      WHERE box_id=chosen;
  END IF;
END//

-- 同一提交内将指定实物从地面箱移到收货人。原货主自己取回时只改变位置。
-- 总账主键不含角色号，同一业务号以 USE 区分卖方出货、BUY / REWARD 区分收货。
CREATE PROCEDURE IF NOT EXISTS godogs_m4_deliver(
  IN business CHAR(32), IN from_actor BIGINT UNSIGNED, IN from_ver BIGINT UNSIGNED,
  IN from_box BIGINT UNSIGNED, IN to_actor BIGINT UNSIGNED, IN to_ver BIGINT UNSIGNED,
  IN to_box BIGINT UNSIGNED, IN mat INT, IN amount INT, IN purchase BOOLEAN)
SQL SECURITY INVOKER
BEGIN
  IF from_actor=to_actor THEN
    CALL godogs_m3_move(from_actor,from_box,to_box,mat,amount);
  ELSE
    UPDATE godogs_m3_stock SET units=units-amount WHERE owner_id=from_actor
      AND box_id=from_box AND kind=mat AND units>=amount AND amount>0;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M4 stock changed'; END IF;
    INSERT INTO godogs_m3_stock VALUES(to_actor,to_box,mat,amount)
      ON DUPLICATE KEY UPDATE units=units+amount;
    -- 野外掉落在被取走之前没有玩家总账，系统仅对实际取得者记入账。
    IF from_actor<900000000 THEN
      CALL godogs_m3_post(from_actor,business,from_ver+1,'USE','ITEM',3103+mat,-amount);
    END IF;
    CALL godogs_m3_post(to_actor,business,to_ver+1,IF(purchase,'BUY','REWARD'),'ITEM',3103+mat,amount);
  END IF;
END//

-- 当场营业箱和本人异场箱。未授权实物在 Scene 按最终可达性裁去，
-- 不把私有库存和他人流水混入广播。营业点按箱返回，每一品类至多一条货单。
CREATE PROCEDURE IF NOT EXISTS godogs_m4_directory(
  IN who BIGINT UNSIGNED, IN target BIGINT UNSIGNED, OUT boxes JSON, OUT entries JSON)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT(
      'box_id',b.box_id,'site_id',b.ground_site,'space_id',b.ground_space,
      'box_version',b.stock_version,'placement_id',b.placed_version,
      'listing_id',b.marker_version,'mine',IF(b.owner_id=who,1,0),'opened',b.opened+0,
      'items',d.items,'offers',d.offers,'asks',d.asks,'updated_ms',b.updated_ms,
      'status',CASE WHEN d.qty=0 THEN '空箱' WHEN b.opened THEN '已开锁'
         WHEN b.marker_version>0 THEN '营业中' WHEN b.last_close=2 THEN '已售罄'
         WHEN b.last_close=1 THEN '已撤单' ELSE '未挂牌' END)),JSON_ARRAY())
    INTO boxes
    FROM godogs_m3_box b JOIN (
      SELECT s.box_id,SUM(s.units) AS qty,
        JSON_ARRAY(MAX(IF(s.kind=0,s.units,0)),MAX(IF(s.kind=1,s.units,0)),
                   MAX(IF(s.kind=2,s.units,0)),MAX(IF(s.kind=3,s.units,0))) AS items,
        JSON_ARRAY(MAX(IF(o.kind=0,o.available,0)),MAX(IF(o.kind=1,o.available,0)),
                   MAX(IF(o.kind=2,o.available,0)),MAX(IF(o.kind=3,o.available,0))) AS offers,
        JSON_ARRAY(MAX(IF(o.kind=0,o.unit_price,0)),MAX(IF(o.kind=1,o.unit_price,0)),
                   MAX(IF(o.kind=2,o.unit_price,0)),MAX(IF(o.kind=3,o.unit_price,0))) AS asks
        FROM godogs_m3_box g JOIN godogs_m3_stock s
          ON s.box_id=g.box_id AND s.owner_id=g.owner_id
        LEFT JOIN godogs_m4_offer o ON o.box_id=g.box_id AND o.kind=s.kind
        WHERE g.ground_space=target OR (g.ground_space IS NOT NULL AND g.owner_id=who)
        GROUP BY s.box_id
    ) d ON d.box_id=b.box_id;
  -- 第三方请求号不下发。箱主和操作人读同一条明细，分别显示收支。
  SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT(
      'box_id',h.box_id,'op',h.action_id,'kind',h.mat,'qty',h.actual_qty,
      'ask_price',h.unit_price,'delta',IF(h.action_id=24,IF(h.character_id=who,-h.amount,h.amount),0),
      'at_ms',h.accepted_ms,'request_id',IF(h.character_id=who,h.request_id,0),'site_id',h.site)),JSON_ARRAY())
    INTO entries FROM (
      SELECT o.character_id,o.request_id,o.action_id,o.box_id,o.actual_qty,o.unit_price,
        o.amount,o.accepted_ms,CAST(JSON_EXTRACT(o.market_request,'$.kind') AS SIGNED) AS mat,
        CAST(JSON_EXTRACT(o.market_request,'$.site') AS SIGNED) AS site
      FROM godogs_m3_order o
      WHERE o.applied AND o.action_id BETWEEN 21 AND 28
        AND (o.stall_owner=who OR o.character_id=who)
      ORDER BY o.seq DESC LIMIT 8
    ) h;
END//

-- 背包散矿进入独立遗物存放位。手抱箱保留原号，工具保持原实例与耐久。
-- 只转实物位置，原主的余额、车仓、营业箱和护送预存不进入遗物。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_fall(
  IN victim BIGINT UNSIGNED, IN life_no BIGINT UNSIGNED, IN attacker BIGINT UNSIGNED,
  IN target BIGINT UNSIGNED, IN at_ms BIGINT UNSIGNED, IN px INT, IN pz INT,
  IN business CHAR(32), OUT remains BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE hand,stash BIGINT UNSIGNED DEFAULT 0;
  DECLARE parts,items,gear JSON;
  DECLARE n,mass_half,slots_used,dummy INT;
  SELECT box_id INTO hand FROM godogs_m3_box WHERE held_by=victim FOR UPDATE;
  SET parts=JSON_ARRAY(0,0,0,0);
  IF hand>0 THEN
    CALL godogs_m3_contents(victim,hand,0,parts,dummy,mass_half,slots_used);
  END IF;
  CALL godogs_m3_contents(victim,0,0,items,n,mass_half,slots_used);
  SELECT JSON_ARRAY_APPEND(items,'$',COALESCE(MAX(IF(kind=6,units,0)),0),
        '$',COALESCE(MAX(IF(kind=7,units,0)),0),'$',COALESCE(MAX(IF(kind=8,units,0)),0))
    INTO items FROM godogs_m3_stock WHERE owner_id=victim AND box_id=0;
  SELECT COALESCE(JSON_ARRAYAGG(tool_id),JSON_ARRAY()) INTO gear FROM godogs_m3_tool
    WHERE owner_id=victim AND NOT retired AND relic_id IS NULL;
  INSERT INTO godogs_m5_relic(victim_id,life_id,attacker_id,space_id,x_cm,z_cm,
      dropped_ms,operation_id,initial_items,initial_tools,initial_hand,initial_box,emptied)
    VALUES(victim,life_no,attacker,target,px,pz,at_ms,business,items,gear,parts,hand,
      slots_used=0 AND hand=0 AND JSON_LENGTH(gear)=0);
  SET remains=LAST_INSERT_ID();
  IF hand>0 THEN
    UPDATE godogs_m3_box SET relic_id=remains,relic_hand=TRUE WHERE box_id=hand;
  END IF;
  IF slots_used>0 THEN
    INSERT INTO godogs_m3_box(owner_id,relic_id) VALUES(victim,remains);
    SET stash=LAST_INSERT_ID();
    UPDATE godogs_m3_stock SET box_id=stash WHERE owner_id=victim AND box_id=0 AND units>0;
  END IF;
  UPDATE godogs_m3_tool SET slot_no=NULL,relic_id=remains
    WHERE owner_id=victim AND NOT retired AND relic_id IS NULL;
  UPDATE godogs_m3_bag SET active_slot=0 WHERE character_id=victim;
END//

-- 按实际所选品类、工具实例或整只手抱箱取得遗物，全部复用已有资产和库存。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_take(
  IN who BIGINT UNSIGNED, IN ver BIGINT UNSIGNED, IN target BIGINT UNSIGNED,
  IN business CHAR(32), IN versions JSON, IN remains BIGINT UNSIGNED,
  IN expected BIGINT UNSIGNED, IN mat INT, IN qty INT, IN tool_in BIGINT UNSIGNED,
  IN carried BIGINT UNSIGNED, IN bag_limit INT, IN slot_limit INT,
  OUT origin BIGINT UNSIGNED, OUT box_out BIGINT UNSIGNED, OUT tool_out BIGINT UNSIGNED,
  OUT items_out JSON, OUT actual INT, OUT why VARCHAR(96) CHARACTER SET utf8mb4)
SQL SECURITY INVOKER
take_step: BEGIN
  DECLARE revision,prior_ver,source_key BIGINT UNSIGNED DEFAULT 0;
  DECLARE packed INT DEFAULT 0;
  DECLARE n,mass_half,slots_used,i,item_qty,tool_weight,asset_key INT DEFAULT 0;
  DECLARE can_fit BOOLEAN DEFAULT FALSE;
  DECLARE available,dummy JSON;
  SET why='',origin=0,box_out=0,tool_out=0,items_out=JSON_ARRAY(0,0,0,0),actual=0;
  SELECT victim_id,relic_version INTO origin,revision FROM godogs_m5_relic
    WHERE relic_id=remains AND space_id=target AND NOT emptied FOR UPDATE;
  IF origin=0 OR expected<>revision THEN
    SET why='遗物已变化，请重新选择'; LEAVE take_step;
  END IF;
  SET prior_ver=CAST(JSON_EXTRACT(versions,CONCAT('$."',origin,'"')) AS UNSIGNED);
  IF prior_ver IS NULL AND origin<900000000 THEN SET why='遗物归属正在交接'; LEAVE take_step; END IF;
  IF mat IN (0,1,2,3,6,7,8) THEN
    SELECT box_id INTO source_key FROM godogs_m3_box
      WHERE relic_id=remains AND NOT relic_hand AND owner_id=origin FOR UPDATE;
    IF source_key=0 OR qty<=0 OR NOT EXISTS(SELECT 1 FROM godogs_m3_stock
        WHERE owner_id=origin AND box_id=source_key AND kind=mat AND units>=qty FOR UPDATE) THEN
      SET why='遗物中该品类余量不足'; LEAVE take_step;
    END IF;
    SET available=JSON_SET(JSON_ARRAY(0,0,0,0,0,0,0,0,0),CONCAT('$[',mat,']'),qty);
    CALL godogs_m3_fits(who,available,bag_limit*2,slot_limit,can_fit);
    IF NOT can_fit THEN SET why='背包剩余格位或负重不足'; LEAVE take_step; END IF;
    CALL godogs_m4_deliver(business,origin,prior_ver,source_key,who,ver,0,mat,qty,FALSE);
    IF NOT EXISTS(SELECT 1 FROM godogs_m3_stock
        WHERE box_id=source_key AND owner_id=origin AND units>0) THEN
      UPDATE godogs_m3_box SET relic_id=NULL,in_use=FALSE WHERE box_id=source_key;
    END IF;
    IF mat<4 THEN SET items_out=JSON_SET(items_out,CONCAT('$[',mat,']'),qty); END IF;
    SET actual=qty;
  ELSEIF mat=4 THEN
    SELECT p.weight_half+t.loaded,p.asset_id,t.loaded INTO tool_weight,asset_key,packed
      FROM godogs_m3_tool t JOIN godogs_m3_spec p ON p.kind=t.kind
      WHERE t.tool_id=tool_in AND t.owner_id=origin AND t.relic_id=remains AND NOT t.retired FOR UPDATE;
    IF asset_key=0 OR qty<>1 THEN SET why='请选择尚未取走的装备'; LEAVE take_step; END IF;
    CALL godogs_m3_bag_state(who,dummy,n,mass_half,slots_used);
    IF mass_half+tool_weight>bag_limit*2 OR slots_used>=slot_limit THEN
      SET why='背包装不下这件装备'; LEAVE take_step;
    END IF;
    IF origin<>who THEN
      IF origin<900000000 THEN
        CALL godogs_m3_post(origin,business,prior_ver+1,'USE','ITEM',asset_key,-1);
        IF packed>0 THEN
          CALL godogs_m3_post(origin,business,prior_ver+1,'USE','ITEM',3109,-packed);
        END IF;
      END IF;
      CALL godogs_m3_post(who,business,ver+1,'REWARD','ITEM',asset_key,1);
      IF packed>0 THEN CALL godogs_m3_post(who,business,ver+1,'REWARD','ITEM',3109,packed); END IF;
    END IF;
    UPDATE godogs_m3_tool SET owner_id=who,relic_id=NULL WHERE tool_id=tool_in AND relic_id=remains;
    SET tool_out=tool_in,actual=1;
  ELSEIF mat=5 THEN
    SELECT box_id INTO source_key FROM godogs_m3_box
      WHERE relic_id=remains AND relic_hand AND owner_id=origin FOR UPDATE;
    IF source_key=0 OR qty<>1 THEN SET why='请选择一只尚未取走的手提箱'; LEAVE take_step; END IF;
    IF carried>0 THEN SET why='请先腾出双手'; LEAVE take_step; END IF;
    CALL godogs_m3_contents(origin,source_key,0,available,n,mass_half,slots_used);
    IF origin<>who THEN
      WHILE i<4 DO
        SET item_qty=CAST(JSON_EXTRACT(available,CONCAT('$[',i,']')) AS SIGNED);
        IF item_qty>0 THEN
          CALL godogs_m3_post(origin,business,prior_ver+1,'USE','ITEM',3103+i,-item_qty);
          CALL godogs_m3_post(who,business,ver+1,'REWARD','ITEM',3103+i,item_qty);
        END IF;
        SET i=i+1;
      END WHILE;
      UPDATE godogs_m3_stock SET owner_id=who WHERE owner_id=origin AND box_id=source_key;
    END IF;
    UPDATE godogs_m3_box SET owner_id=who,relic_id=NULL,relic_hand=FALSE
      WHERE box_id=source_key AND relic_id=remains;
    SET box_out=source_key,items_out=available,actual=n;
  ELSE
    SET why='请选择有效的遗物品类'; LEAVE take_step;
  END IF;
  IF origin<>who AND origin<900000000 THEN
    UPDATE phase6_player.player_owner_guard SET asset_version=prior_ver+1
      WHERE character_id=origin AND asset_version=prior_ver;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M5 relic owner changed'; END IF;
  END IF;
  UPDATE godogs_m5_relic SET relic_version=revision+1,
    emptied=NOT EXISTS(SELECT 1 FROM godogs_m3_box WHERE relic_id=remains)
      AND NOT EXISTS(SELECT 1 FROM godogs_m3_tool WHERE relic_id=remains)
    WHERE relic_id=remains AND relic_version=revision;
  IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M5 relic changed'; END IF;
END//

CREATE PROCEDURE IF NOT EXISTS godogs_m5_lock(
  IN worker VARCHAR(96), IN parties JSON, OUT versions JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE actor_id,prior BIGINT UNSIGNED DEFAULT 0;
  SET versions=JSON_OBJECT();
  guard_loop: LOOP
    SELECT MIN(c.actor) INTO actor_id FROM JSON_TABLE(parties,'$[*]'
      COLUMNS(actor BIGINT UNSIGNED PATH '$')) c WHERE c.actor>actor_id;
    IF actor_id IS NULL THEN LEAVE guard_loop; END IF;
    SET prior=NULL;
    SELECT asset_version INTO prior FROM phase6_player.player_owner_guard
      WHERE character_id=actor_id AND active AND owner_instance_id=worker FOR UPDATE;
    IF prior IS NOT NULL THEN
      SET versions=JSON_SET(versions,CONCAT('$."',actor_id,'"'),prior);
    END IF;
  END LOOP;
END//

-- 确认该名额仍未结算。退款和发放使用同一个终态字段，任何重放都不再改钱。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_settle(
  IN job_id BIGINT UNSIGNED, IN seat_idx INT, IN pay_guard BOOLEAN, IN cause VARCHAR(96),
  IN at_ms BIGINT UNSIGNED, IN versions JSON)
SQL SECURITY INVOKER
settle_step: BEGIN
  DECLARE boss,escort,payee,next_ver BIGINT UNSIGNED DEFAULT 0;
  DECLARE cost INT;
  DECLARE payment CHAR(32) CHARACTER SET ascii;
  SELECT e.employer_id,COALESCE(s.guard_id,0),e.fee INTO boss,escort,cost
    FROM godogs_m5_escort e JOIN godogs_m5_slot s USING(contract_id)
    WHERE e.contract_id=job_id AND s.seat_no=seat_idx AND s.stage<6 FOR UPDATE;
  IF boss=0 THEN LEAVE settle_step; END IF;
  SET pay_guard=pay_guard AND escort>0,payee=IF(pay_guard,escort,boss),payment=REPLACE(UUID(),'-','');
  IF JSON_EXTRACT(versions,CONCAT('$."',payee,'"')) IS NULL THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M5 payee unavailable';
  END IF;
  SELECT asset_version+1 INTO next_ver FROM phase6_player.player_owner_guard
    WHERE character_id=payee FOR UPDATE;
  UPDATE godogs_m5_slot SET stage=IF(pay_guard,6,7),settled_ms=at_ms,payment_id=payment,
      paused=FALSE,cancel_after_pvp=FALSE,reason=cause
    WHERE contract_id=job_id AND seat_no=seat_idx AND stage<6;
  IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M5 slot changed'; END IF;
  CALL godogs_m3_post(payee,payment,next_ver,'REWARD','CURRENCY',1,cost);
  UPDATE phase6_player.player_owner_guard SET asset_version=next_ver WHERE character_id=payee;
  INSERT INTO godogs_m5_cash(contract_id,who_id,other_id,delta,at_ms,reason,request_id,operation_id)
    VALUES(job_id,boss,escort,IF(pay_guard,0,cost),at_ms,cause,0,payment);
  IF escort>0 THEN
    INSERT INTO godogs_m5_cash(contract_id,who_id,other_id,delta,at_ms,reason,request_id,operation_id)
      VALUES(job_id,escort,boss,IF(pay_guard,cost,0),at_ms,cause,0,payment);
  END IF;
  IF NOT EXISTS(SELECT 1 FROM godogs_m5_slot WHERE contract_id=job_id AND stage<6) THEN
    UPDATE godogs_m5_escort SET phase=3 WHERE contract_id=job_id;
  END IF;
END//

-- 仅从服务端现场事实取角色位置。缺席或重连保护期不生成新的有效随行时间。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_where(
  IN actors JSON, IN person BIGINT UNSIGNED, OUT px INT, OUT pz INT, OUT connected BOOLEAN)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SET px=0,pz=0,connected=FALSE;
  SELECT ROUND(a.ax*100),ROUND(a.az*100),a.present_flag=1 INTO px,pz,connected
    FROM JSON_TABLE(actors,'$[*]' COLUMNS(
      actor BIGINT UNSIGNED PATH '$.id',ax DOUBLE PATH '$.x',az DOUBLE PATH '$.z',
      present_flag INT PATH '$.online')) a WHERE a.actor=person LIMIT 1;
END//

-- 兼容升级前缺少现场合同结果的死亡日志。只处理实际受影响的名额和预存退款。
CREATE PROCEDURE IF NOT EXISTS godogs_legacy_escort_death(
  IN person BIGINT UNSIGNED, IN target BIGINT UNSIGNED,
  IN at_ms BIGINT UNSIGNED, IN versions JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE done BOOLEAN DEFAULT FALSE;
  DECLARE cid,boss BIGINT UNSIGNED;
  DECLARE seat_idx INT;
  DECLARE pending CURSOR FOR
    SELECT e.contract_id,e.employer_id,s.seat_no
    FROM godogs_m5_escort e JOIN godogs_m5_slot s USING(contract_id)
    WHERE e.space_id=target AND e.phase<3 AND s.stage<6
      AND (e.employer_id=person OR s.guard_id=person)
    ORDER BY e.contract_id,s.seat_no;
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET done=TRUE;
  OPEN pending;
  end_loop: LOOP
    FETCH pending INTO cid,boss,seat_idx;
    IF done THEN LEAVE end_loop; END IF;
    CALL godogs_m5_settle(cid,seat_idx,FALSE,
        IF(person=boss,'雇主死亡，退还预存','护卫死亡，退还预存'),at_ms,versions);
  END LOOP;
  CLOSE pending;
END//

-- 现场冻结前已发布离场对合同和委托的影响。这里只核对该会话离场是否已提交。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_leave(
  IN who BIGINT UNSIGNED, IN sess BIGINT UNSIGNED, IN target BIGINT UNSIGNED,
  IN worker VARCHAR(96), IN time_out INT)
SQL SECURITY INVOKER
BEGIN
  DECLARE decision INT DEFAULT 0;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  IF EXISTS(SELECT 1 FROM phase6_player.player_character
       WHERE character_id=who AND session_epoch=sess AND NOT has_session FOR SHARE)
     AND EXISTS(SELECT 1 FROM admission_seat WHERE character_id=who AND session_epoch=sess
       AND worker_instance_id=worker AND space_id=target AND state='LEFT' AND NOT has_avatar FOR SHARE) THEN
    SET decision=1;
  END IF;
  COMMIT;
  SELECT decision;
END//

-- 发布时预存资金，接单时独占同一名额。就绪、出发、解约和阶段推进只接收现场结果。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_command(
  IN who BIGINT UNSIGNED, IN target BIGINT UNSIGNED, IN business CHAR(32), IN rid BIGINT UNSIGNED,
  IN action_in INT, IN cid BIGINT UNSIGNED, IN site INT, IN cost INT, IN seats_in INT,
  IN px INT, IN pz INT, IN worker VARCHAR(96),
  IN at_ms BIGINT UNSIGNED, IN versions JSON,
  OUT job_out BIGINT UNSIGNED, OUT paid_out INT, OUT actual_out INT, OUT why VARCHAR(96) CHARACTER SET utf8mb4)
SQL SECURITY INVOKER
contract_step: BEGIN
  DECLARE boss,next_ver BIGINT UNSIGNED DEFAULT 0;
  DECLARE gx,gz,chosen,i,trip_phase,grace,owner_valid INT DEFAULT 0;
  DECLARE total_due BIGINT DEFAULT 0;
  SET why='',paid_out=0,actual_out=0,job_out=cid;
  IF action_in NOT IN (35,36) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Godogs escort registration required';
  END IF;
  IF EXISTS(SELECT 1 FROM godogs_m5_escort e
      WHERE e.phase<3 AND (e.employer_id=who OR EXISTS(SELECT 1 FROM godogs_m5_slot s
        WHERE s.contract_id=e.contract_id AND s.guard_id=who AND s.stage<6))) THEN
    SET why='请先结束当前护送合同'; LEAVE contract_step;
  END IF;
  IF action_in=35 THEN
    IF site NOT IN (1,2) OR seats_in NOT BETWEEN 1 AND 2 OR cost<=0 THEN
      SET why='请选择终点、1 或 2 个名额及正整数报酬'; LEAVE contract_step;
    END IF;
    SET gx=IF(site=1,2800,5200),gz=IF(site=1,1400,16900);
    IF POW(px-gx,2)+POW(pz-gz,2)<=9000000 THEN
      SET why='终点须距发单位置超过 30 米'; LEAVE contract_step;
    END IF;
    SET total_due=CAST(cost AS SIGNED)*seats_in;
    IF NOT EXISTS(SELECT 1 FROM phase6_player.asset_balance
        WHERE character_id=who AND asset_kind='CURRENCY' AND asset_id=1 AND quantity>=total_due FOR UPDATE) THEN
      SET why='可用余额不足以预存全部报酬'; LEAVE contract_step;
    END IF;
    SET next_ver=CAST(JSON_EXTRACT(versions,CONCAT('$."',who,'"')) AS UNSIGNED)+1;
    CALL godogs_m3_post(who,business,next_ver,'BUY','CURRENCY',1,-total_due);
    INSERT INTO godogs_m5_escort(employer_id,space_id,site_id,fee,seats,start_x,start_z,
      goal_x,goal_z,created_ms,deadline_ms)
      VALUES(who,target,site,cost,seats_in,px,pz,gx,gz,at_ms,at_ms+300000);
    SET job_out=LAST_INSERT_ID(),i=1,paid_out=total_due,actual_out=seats_in;
    SELECT grace_ms INTO grace FROM godogs_m5_escort WHERE contract_id=job_out;
    WHILE i<=seats_in DO
      INSERT INTO godogs_m5_slot(contract_id,seat_no,deadline_ms,last_ms,grace_left)
        VALUES(job_out,i,at_ms+300000,at_ms,grace);
      SET i=i+1;
    END WHILE;
    INSERT INTO godogs_m5_cash(contract_id,who_id,other_id,delta,at_ms,reason,request_id,operation_id)
      VALUES(job_out,who,0,-total_due,at_ms,'预存护送报酬',rid,business);
    LEAVE contract_step;
  END IF;
  SELECT employer_id,phase,fee INTO boss,trip_phase,total_due
    FROM godogs_m5_escort WHERE contract_id=cid AND space_id=target AND phase<3 FOR UPDATE;
  -- 申请不改雇主资产。名额与合同锁保护竞争，只读取已提交的雇主归属。
  SELECT COUNT(*) INTO owner_valid FROM phase6_player.player_owner_guard
    WHERE character_id=boss AND active AND owner_instance_id=worker;
  IF boss=0 OR owner_valid<>1 THEN
    SET why='合同已结束或已变化，请刷新'; LEAVE contract_step;
  END IF;
  IF trip_phase<>1 THEN SET why='合同已经出发'; LEAVE contract_step; END IF;
  IF action_in=36 THEN
    IF NOT EXISTS(SELECT 1 FROM phase6_player.asset_balance
        WHERE character_id=who AND asset_kind='CURRENCY' AND asset_id=1
          AND quantity+total_due<=2147483647 FOR UPDATE) THEN
      SET why='领取报酬后余额将超出限额'; LEAVE contract_step;
    END IF;
    SELECT seat_no INTO chosen FROM godogs_m5_slot WHERE contract_id=cid AND stage=0
      AND NOT paused AND deadline_ms>at_ms ORDER BY seat_no LIMIT 1 FOR UPDATE;
    IF chosen=0 THEN SET why='名额已满、暂停或已过期'; LEAVE contract_step; END IF;
    IF EXISTS(SELECT 1 FROM godogs_m5_slot WHERE contract_id=cid AND guard_id=who) THEN
      SET why='已退出此合同，不能再次接取'; LEAVE contract_step;
    END IF;
    UPDATE godogs_m5_slot SET guard_id=who,stage=1,last_ms=at_ms
      WHERE contract_id=cid AND seat_no=chosen AND stage=0;
    SET actual_out=1;
  END IF;
END//

-- 车权和全部普通随车实物一起易主。单车最多四箱，按实际货主、品类合并扣账。
-- 同一业务号的车辆分录使用主号，货主按升序取得 C0001 等明细号，避免跨货主冲突。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_claim(
  IN who BIGINT UNSIGNED, IN ver BIGINT UNSIGNED, IN business CHAR(32),
  IN prior_owner BIGINT UNSIGNED, IN cargo BIGINT UNSIGNED, IN versions JSON,
  OUT taken JSON, OUT audit JSON, OUT why VARCHAR(96) CHARACTER SET utf8mb4)
SQL SECURITY INVOKER
claim_step: BEGIN
  DECLARE row_idx,n,mat,actor_idx INT DEFAULT 0;
  DECLARE source_id,source_ver,car_ver BIGINT UNSIGNED;
  DECLARE sub_id CHAR(32) CHARACTER SET ascii;
  DECLARE moves JSON;
  SET why='',taken=JSON_ARRAY(0,0,0,0),audit=JSON_ARRAY();
  SET car_ver=CAST(JSON_EXTRACT(versions,CONCAT('$."',prior_owner,'"')) AS UNSIGNED);
  IF car_ver IS NULL OR NOT EXISTS(SELECT 1 FROM phase6_player.asset_balance
      WHERE character_id=prior_owner AND asset_kind='ITEM' AND asset_id=3102 AND quantity>=1 FOR UPDATE) THEN
    SET why='原车主写权或车辆账目已变化'; LEAVE claim_step;
  END IF;
  SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT('owner',owner_id,'box',box_id,'contents',contents)),JSON_ARRAY())
    INTO audit FROM godogs_m3_payload WHERE cargo_id=cargo;
  SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT('owner',a.actor,'kind',a.mat,'n',a.units,'idx',a.idx)),JSON_ARRAY())
    INTO moves FROM (
      SELECT b.owner_id AS actor,s.kind AS mat,SUM(s.units) AS units,
             DENSE_RANK() OVER(ORDER BY b.owner_id) AS idx
        FROM godogs_m3_box b JOIN godogs_m3_stock s ON b.owner_id=s.owner_id AND b.box_id=s.box_id
        WHERE b.cargo_id=cargo AND b.owner_id<>who AND s.units>0
        GROUP BY b.owner_id,s.kind
    ) a;
  IF EXISTS(SELECT 1 FROM JSON_TABLE(moves,'$[*]' COLUMNS(
       actor BIGINT UNSIGNED PATH '$.owner',k INT PATH '$.kind',amount INT PATH '$.n')) t
     LEFT JOIN phase6_player.asset_balance a ON a.character_id=t.actor AND a.asset_kind='ITEM'
       AND a.asset_id=3103+t.k
     WHERE a.quantity IS NULL OR a.quantity<t.amount OR
       JSON_EXTRACT(versions,CONCAT('$."',t.actor,'"')) IS NULL FOR UPDATE OF a) THEN
    SET why='随车实物归属或余量变化，未转移车辆'; LEAVE claim_step;
  END IF;
  CALL godogs_m3_post(prior_owner,business,car_ver+1,'USE','ITEM',3102,-1);
  CALL godogs_m3_post(who,business,ver+1,'REWARD','ITEM',3102,1);
  WHILE row_idx<JSON_LENGTH(moves) DO
    SELECT t.actor,t.k,t.amount,t.idx INTO source_id,mat,n,actor_idx
      FROM JSON_TABLE(JSON_EXTRACT(moves,CONCAT('$[',row_idx,']')),'$' COLUMNS(
        actor BIGINT UNSIGNED PATH '$.owner',k INT PATH '$.kind',
        amount INT PATH '$.n',idx INT PATH '$.idx')) t;
    SET source_ver=CAST(JSON_EXTRACT(versions,CONCAT('$."',source_id,'"')) AS UNSIGNED),
        sub_id=CONCAT(LEFT(business,27),'C',LPAD(actor_idx,4,'0'));
    CALL godogs_m3_post(source_id,sub_id,source_ver+1,'USE','ITEM',3103+mat,-n);
    CALL godogs_m3_post(who,sub_id,ver+1,'REWARD','ITEM',3103+mat,n);
    SET taken=JSON_SET(taken,CONCAT('$[',mat,']'),n+CAST(JSON_EXTRACT(taken,CONCAT('$[',mat,']')) AS SIGNED)),
        row_idx=row_idx+1;
  END WHILE;
  UPDATE phase6_player.player_owner_guard g SET g.asset_version=g.asset_version+1
    WHERE g.character_id=prior_owner OR (g.character_id<>who AND g.character_id IN
      (SELECT b.owner_id FROM godogs_m3_box b WHERE b.cargo_id=cargo));
  UPDATE godogs_m3_stock s JOIN godogs_m3_box b ON b.owner_id=s.owner_id AND b.box_id=s.box_id
    SET s.owner_id=who WHERE b.cargo_id=cargo AND b.owner_id<>who;
  UPDATE godogs_m3_box SET owner_id=who WHERE cargo_id=cargo AND owner_id<>who;
END//

-- 近场查询仅发送最近的 16 处未取空遗物。Scene 发给客户端前再检查距离和可达性。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_nearby(
  IN target BIGINT UNSIGNED, IN px INT, IN pz INT, OUT result_list JSON)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  DECLARE done BOOLEAN DEFAULT FALSE;
  DECLARE remains,origin,revision,hand,stash BIGINT UNSIGNED;
  DECLARE rx,rz,n,weight_out,slots_used,m6,m7,m8 INT;
  DECLARE items,parts,gear JSON;
  DECLARE nearby CURSOR FOR SELECT r.relic_id,r.victim_id,r.relic_version,r.x_cm,r.z_cm
    FROM godogs_m5_relic r WHERE r.space_id=target AND NOT r.emptied
      AND POW(r.x_cm-px,2)+POW(r.z_cm-pz,2)<=3240000
    ORDER BY POW(r.x_cm-px,2)+POW(r.z_cm-pz,2),r.relic_id DESC LIMIT 16;
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET done=TRUE;
  SET result_list=JSON_ARRAY();
  OPEN nearby;
  nearby_loop: LOOP
    FETCH nearby INTO remains,origin,revision,rx,rz;
    IF done THEN LEAVE nearby_loop; END IF;
    SET items=JSON_ARRAY(0,0,0,0),parts=items,gear=JSON_ARRAY(),hand=0,stash=0,m6=0,m7=0,m8=0;
    IF POW(rx-px,2)+POW(rz-pz,2)<=62500 THEN
      SELECT COALESCE(MAX(IF(relic_hand,box_id,0)),0),COALESCE(MAX(IF(NOT relic_hand,box_id,0)),0)
        INTO hand,stash FROM godogs_m3_box WHERE relic_id=remains;
      IF hand>0 THEN CALL godogs_m3_contents(origin,hand,0,parts,n,weight_out,slots_used); END IF;
      IF stash>0 THEN
        CALL godogs_m3_contents(origin,stash,0,items,n,weight_out,slots_used);
        SELECT COALESCE(MAX(IF(kind=6,units,0)),0),COALESCE(MAX(IF(kind=7,units,0)),0),
               COALESCE(MAX(IF(kind=8,units,0)),0)
          INTO m6,m7,m8 FROM godogs_m3_stock WHERE owner_id=origin AND box_id=stash;
      END IF;
      SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT('tool_id',t.tool_id,'kind',t.kind,
        'durability',t.durability,'max_durability',t.max_durability,'weight_half',p.weight_half,
        'loaded',t.loaded,'capacity',p.capacity)),JSON_ARRAY())
        INTO gear FROM godogs_m3_tool t JOIN godogs_m3_catalog p ON p.kind=t.kind AND p.space_id=target WHERE t.relic_id=remains;
    END IF;
    SET result_list=JSON_ARRAY_APPEND(result_list,'$',JSON_OBJECT(
      'remains_id',remains,'owner_id',origin,'version',revision,'x',rx,'z',rz,
      'items',items,'tools',gear,'held_id',hand,'held_items',parts,'ammo',m6,'medicine',m7,'marks',m8));
  END LOOP;
  CLOSE nearby;
END//

-- 现场按可见性生成招募与成员投影。Platform 只返回本人已经落账的最近十条流水。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_history(IN who BIGINT UNSIGNED, OUT history JSON)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT('contract_id',h.contract_id,'other_id',h.other_id,
      'delta',h.delta,'at_ms',h.at_ms,'reason',h.reason,'request_id',h.request_id)),JSON_ARRAY())
    INTO history FROM (SELECT * FROM godogs_m5_cash WHERE who_id=who ORDER BY seq DESC LIMIT 10) h;
END//

-- 在既有 int32 余额上为未结名额留出收入空间，售矿后也能执行全额支付或退款。
CREATE PROCEDURE IF NOT EXISTS godogs_m5_hold(IN who BIGINT UNSIGNED, OUT reserved_cash BIGINT)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SELECT COALESCE(SUM(e.fee),0) INTO reserved_cash FROM godogs_m5_escort e
    JOIN godogs_m5_slot s USING(contract_id)
    WHERE e.phase<3 AND s.stage<6 AND (e.employer_id=who OR s.guard_id=who);
END//

-- 角色熟练度按剑、刀、长柄、远程四类记录，接触者或有效防御者才能增长。
-- Scene 已按武器种类和时限确定成长。仅持久化确实发生的升级，重放取相同分数。
CREATE PROCEDURE IF NOT EXISTS godogs_apply_practice(
  IN changes JSON, IN at_ms BIGINT UNSIGNED, IN versions JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE person BIGINT UNSIGNED;
  DECLARE idx,kind_in,points INT DEFAULT 0;
  DECLARE entry JSON;
  WHILE idx<COALESCE(JSON_LENGTH(changes),0) DO
    SET entry=JSON_EXTRACT(changes,CONCAT('$[',idx,']')),idx=idx+1,
        person=JSON_EXTRACT(entry,'$.id'),kind_in=JSON_EXTRACT(entry,'$.family'),
        points=JSON_EXTRACT(entry,'$.score');
    IF JSON_EXTRACT(versions,CONCAT('$."',person,'"')) IS NULL
       OR kind_in NOT BETWEEN 4 AND 7 OR points NOT BETWEEN 1 AND 100 THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat practice invalid';
    END IF;
    INSERT INTO godogs_combat_mastery(character_id,family,score,last_ms)
      VALUES(person,kind_in,points,at_ms)
      ON DUPLICATE KEY UPDATE last_ms=IF(points>score,at_ms,last_ms),score=GREATEST(points,score);
  END WHILE;
END//

-- 只处理 Scene 宣告的死亡。生死代次、遗物和雇佣结算必须一同提交。
CREATE PROCEDURE IF NOT EXISTS godogs_apply_falls(
  IN who BIGINT UNSIGNED, IN target BIGINT UNSIGNED, IN rid BIGINT UNSIGNED,
  IN at_ms BIGINT UNSIGNED, IN business CHAR(32), IN facts JSON,
  IN versions JSON, INOUT outcome JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE other_id,other_life,remains BIGINT UNSIGNED DEFAULT 0;
  DECLARE vx,vz,idx INT DEFAULT 0;
  DECLARE contact_list,entry,details,one_result JSON;
  SET contact_list=JSON_EXTRACT(facts,'$.hits'),details=JSON_ARRAY();
  contacts_loop: WHILE idx<COALESCE(JSON_LENGTH(contact_list),0) DO
    SET entry=JSON_EXTRACT(contact_list,CONCAT('$[',idx,']')),idx=idx+1,
        other_id=JSON_EXTRACT(entry,'$.victim'),other_life=JSON_EXTRACT(entry,'$.vlife');
    IF other_id>=900000000 OR NOT (CAST(JSON_EXTRACT(entry,'$.hp') AS SIGNED) <=> 0) THEN
      ITERATE contacts_loop;
    END IF;
    IF other_id=who OR JSON_EXTRACT(versions,CONCAT('$."',other_id,'"')) IS NULL THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat invalid death target';
    END IF;
    SET vx=ROUND(JSON_EXTRACT(entry,'$.vx')*100),vz=ROUND(JSON_EXTRACT(entry,'$.vz')*100);
    UPDATE godogs_m5_life SET hp=0,last_attacker=who,last_hit=rid,hit_ms=at_ms
      WHERE character_id=other_id AND life_id=other_life AND hp>0;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat victim life changed'; END IF;
    CALL godogs_m5_fall(other_id,other_life,who,target,at_ms,vx,vz,business,remains);
    UPDATE phase6_player.player_owner_guard SET asset_version=asset_version+1
      WHERE character_id=other_id;
    IF COALESCE(JSON_EXTRACT(facts,'$.world'),0)<>1 THEN
      CALL godogs_legacy_escort_death(other_id,target,at_ms,versions);
    END IF;
    SET one_result=JSON_OBJECT('victim_id',other_id,'victim_life',other_life,
      'victim_hp',0,'damage',JSON_EXTRACT(entry,'$.damage'),'remains',remains);
    IF JSON_LENGTH(details)=0 THEN SET outcome=one_result; END IF;
    SET details=JSON_ARRAY_APPEND(details,'$',CAST(one_result AS JSON));
  END WHILE;
  SET outcome=JSON_SET(outcome,'$.hits',CAST(details AS JSON));
END//

-- op 对应 MiningRequest。重试只读取原决定，不重抽掉落或重算交货价。
-- 公开兽群只保存生命及重生时刻。运动和预告由所属场景推进，所有玩家共享同一轮生命。
CREATE TABLE IF NOT EXISTS godogs_beast (
  beast_id BIGINT UNSIGNED PRIMARY KEY, space_id BIGINT UNSIGNED NOT NULL,
  kind INT NOT NULL, life_id BIGINT UNSIGNED NOT NULL, hp INT NOT NULL, max_hp INT NOT NULL,
  next_ms BIGINT UNSIGNED NOT NULL DEFAULT 0, last_hit BIGINT UNSIGNED NOT NULL DEFAULT 0,
  last_by BIGINT UNSIGNED NOT NULL DEFAULT 0,
  UNIQUE(space_id,kind), CHECK(hp=0 OR hp=max_hp)
) ENGINE=InnoDB//

-- 同一现场轮流发布。接取、触发、亲自参与、入账或失败都可以在同一张委托上核对。
CREATE TABLE IF NOT EXISTS godogs_bounty (
  hunt_id BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT, space_id BIGINT UNSIGNED NOT NULL,
  hunter BIGINT UNSIGNED NOT NULL, hunter_life BIGINT UNSIGNED NOT NULL,
  beast_life BIGINT UNSIGNED NOT NULL DEFAULT 0, stage INT NOT NULL DEFAULT 1,
  deadline_ms BIGINT UNSIGNED NOT NULL, next_ms BIGINT UNSIGNED NOT NULL DEFAULT 0,
  reward INT NOT NULL DEFAULT 300, payment CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NULL UNIQUE,
  note VARCHAR(96) CHARACTER SET utf8mb4 NOT NULL, KEY latest(space_id,hunt_id),
  CHECK(stage BETWEEN 1 AND 5)
) ENGINE=InnoDB//

-- 同一死亡的装备和印记都放入 M5 遗物，取得时仍按 M3 格位和负重转移。
CREATE PROCEDURE IF NOT EXISTS godogs_hunt_drop(
    IN animal BIGINT UNSIGNED, IN generation BIGINT UNSIGNED, IN slayer BIGINT UNSIGNED,
    IN zone BIGINT UNSIGNED, IN at_ms BIGINT UNSIGNED, IN x_cm_in INT, IN z_cm_in INT,
    IN species INT, OUT remains BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE container,gear BIGINT UNSIGNED DEFAULT 0;
  DECLARE kit INT DEFAULT 0;
  INSERT INTO godogs_m3_bag(character_id,grant_id) VALUES(animal,REPLACE(UUID(),'-',''))
    ON DUPLICATE KEY UPDATE character_id=animal;
  INSERT INTO godogs_m5_relic(victim_id,life_id,attacker_id,space_id,x_cm,z_cm,dropped_ms,
      operation_id,initial_items,initial_tools,initial_hand,initial_box)
    VALUES(animal,generation,slayer,zone,x_cm_in,z_cm_in,at_ms,REPLACE(UUID(),'-',''),
      JSON_ARRAY(0,0,0,0,0,0,IF(species<3,1,2)),JSON_ARRAY(),JSON_ARRAY(0,0,0,0),0);
  SET remains=LAST_INSERT_ID();
  INSERT INTO godogs_m3_box(owner_id,relic_id) VALUES(animal,remains);
  SET container=LAST_INSERT_ID();
  INSERT INTO godogs_m3_stock(owner_id,box_id,kind,units) VALUES(animal,container,8,IF(species<3,1,2));
  IF species>=3 THEN
    SET kit=4+MOD(generation+species,7);
    INSERT INTO godogs_m3_tool(owner_id,kind,durability,max_durability,relic_id) VALUES(animal,kit,1,1,remains);
    SET gear=LAST_INSERT_ID();
    UPDATE godogs_m5_relic SET initial_tools=JSON_ARRAY(gear) WHERE relic_id=remains;
  END IF;
END//

-- 初始化出生点、登记新委托和执行已记录的生命变化。仅旧 WAL 从原始位置重建委托资格。
CREATE PROCEDURE IF NOT EXISTS godogs_hunt(
  IN who BIGINT UNSIGNED, IN zone BIGINT UNSIGNED, IN rid BIGINT UNSIGNED,
  IN op_in INT, IN at_ms BIGINT UNSIGNED, IN facts JSON, IN versions JSON,
  INOUT result_in JSON, OUT why_out VARCHAR(96) CHARACTER SET utf8mb4)
SQL SECURITY INVOKER
hunt_step: BEGIN
  DECLARE job_id,owner_no,owner_life,elite_life,expires,ready_ms,pay_ver BIGINT UNSIGNED DEFAULT 0;
  DECLARE creature,generation,dead_id,person,body_life,relic,event_key BIGINT UNSIGNED DEFAULT 0;
  DECLARE entry_stage,prize,hx,hz,health,current_hp,damage,actual,k,idx,xp,zp,outcome INT DEFAULT 0;
  DECLARE present,eligible,won BOOLEAN DEFAULT FALSE;
  DECLARE elite_hp INT DEFAULT NULL;
  DECLARE beast_count INT DEFAULT 0;
  DECLARE events,entry,actors_in,contacts,hit_list JSON;
  DECLARE payment_id CHAR(32) CHARACTER SET ascii;
  DECLARE journaled,scene_owned,needs_bounty BOOLEAN DEFAULT FALSE;
  SET journaled=COALESCE(JSON_EXTRACT(facts,'$.journal'),0)=1,
      scene_owned=COALESCE(JSON_EXTRACT(facts,'$.world'),0)=1;
  SET why_out='',actors_in=JSON_EXTRACT(facts,'$.actors'),events=JSON_EXTRACT(facts,'$.hunt'),
      contacts=JSON_EXTRACT(facts,'$.hits'),hit_list=COALESCE(JSON_EXTRACT(result_in,'$.hits'),JSON_ARRAY());
  -- 每个场景各有两处普通活动区、一个公开委托位和一个自然精英位，生命号只在复生、回巢时增长。
  -- 已创建的兽群无需重复插入或锁定，避免刷新与掉落争用同一行。
  IF NOT journaled THEN
    SELECT COUNT(*) INTO beast_count FROM godogs_beast WHERE space_id=zone;
  END IF;
  IF NOT journaled AND beast_count<4 THEN
    INSERT IGNORE INTO godogs_beast(beast_id,space_id,kind,life_id,hp,max_hp,next_ms) VALUES
      (900000000+zone*10+1,zone,1,1,60,60,0),(900000000+zone*10+2,zone,2,1,70,70,0),
      (900000000+zone*10+3,zone,3,0,0,180,0),(900000000+zone*10+4,zone,4,0,0,145,at_ms+90000);
  END IF;
  -- 新场景已给出确切委托结果。普通怪掉落不读取或独占无关的赏金单。
  SET needs_bounty=journaled AND NOT scene_owned AND (op_in=-2 OR EXISTS(
      SELECT 1 FROM JSON_TABLE(contacts,'$[*]' COLUMNS(species INT PATH '$.kind')) h
        WHERE h.species=3 OR h.species=0));
  IF op_in=48 THEN
    -- 首轮委托尚无记录，不能依靠空结果加锁。仅占用本场固定的公开精英位。
    SELECT hp INTO elite_hp FROM godogs_beast WHERE space_id=zone AND kind=3 FOR UPDATE;
    IF elite_hp IS NULL THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Godogs bounty slot missing'; END IF;
  END IF;
  IF needs_bounty OR op_in=48 THEN
    SELECT hunt_id,hunter,hunter_life,beast_life,stage,deadline_ms,next_ms,reward
      INTO job_id,owner_no,owner_life,elite_life,entry_stage,expires,ready_ms,prize
      FROM godogs_bounty WHERE space_id=zone ORDER BY hunt_id DESC LIMIT 1 FOR UPDATE;
  END IF;
  IF needs_bounty AND entry_stage BETWEEN 1 AND 3 THEN
    CALL godogs_m5_where(actors_in,owner_no,hx,hz,present);
    -- 范围攻击先由 godogs_apply_falls 写入玩家死亡。同一击若也击败精英，
    -- 已参与者按该击前的生命判定。只认本事务生成的致死记录，不能沿用旧伤或旧生命。
    SET eligible=EXISTS(SELECT 1 FROM godogs_m5_life l
      WHERE l.character_id=owner_no AND l.life_id=owner_life AND
        (l.hp>0 OR (entry_stage=3 AND op_in IN (30,40,41,42,50,51)
          AND l.hp=0 AND l.last_hit=rid AND l.last_attacker=who
          AND EXISTS(SELECT 1 FROM JSON_TABLE(hit_list,'$[*]' COLUMNS(
              victim_no BIGINT UNSIGNED PATH '$.victim_id',victim_gen BIGINT UNSIGNED PATH '$.victim_life',
              damage_done INT PATH '$.damage',drop_no BIGINT UNSIGNED PATH '$.remains')) p
            WHERE p.victim_no=owner_no AND p.victim_gen=owner_life
              AND p.damage_done>0 AND p.drop_no>0))))
      AND EXISTS(SELECT 1 FROM JSON_TABLE(actors_in,'$[*]' COLUMNS(a BIGINT UNSIGNED PATH '$.id')) obs
        WHERE obs.a=owner_no);
    IF at_ms>=expires OR NOT eligible THEN
      UPDATE godogs_bounty SET stage=5,next_ms=at_ms+30000,
        note=IF(at_ms>=expires,'委托已过期','接单人死亡或已离场') WHERE hunt_id=job_id;
      SET entry_stage=5,ready_ms=at_ms+30000;
    END IF;
    SET eligible=eligible AND POW(hx-4000,2)+POW(hz-11200,2)<=12250000;
  END IF;
  IF op_in=48 THEN
    IF entry_stage BETWEEN 1 AND 3 OR ready_ms>at_ms THEN
      SET why_out='本轮已接取或尚未重新发布'; LEAVE hunt_step;
    END IF;
    IF elite_hp>0 THEN
      SET why_out='上一轮精英仍在现场，结束遭遇后再接'; LEAVE hunt_step;
    END IF;
    INSERT INTO godogs_bounty(space_id,hunter,hunter_life,deadline_ms,note)
      SELECT zone,who,life_id,at_ms+600000,'已接取，前往弯道上的精英活动区'
        FROM godogs_m5_life WHERE character_id=who AND hp>0;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Godogs bounty actor changed'; END IF;
    SET result_in=JSON_SET(result_in,'$.hunt_id',LAST_INSERT_ID());
    LEAVE hunt_step;
  END IF;
  -- 有效参与以本次生命为准。先处理怪物已确定的攻击，再处理同一结算步开始时已成立的玩家攻击。
  SET idx=0;
  hunt_events: WHILE idx<COALESCE(JSON_LENGTH(events),0) DO
    SET entry=JSON_EXTRACT(events,CONCAT('$[',idx,']')),idx=idx+1;
    SET creature=JSON_EXTRACT(entry,'$.id'),generation=JSON_EXTRACT(entry,'$.life'),k=0;
    IF scene_owned AND (JSON_EXTRACT(entry,'$.spawn')=1 OR JSON_EXTRACT(entry,'$.despawn')=1
        OR JSON_EXTRACT(entry,'$.next_ms') IS NOT NULL) THEN
      CALL godogs_scene_hunt(zone,at_ms,entry);
      ITERATE hunt_events;
    END IF;
    SELECT kind INTO k FROM godogs_beast
      WHERE beast_id=creature AND life_id=generation AND hp>0 AND space_id=zone FOR UPDATE;
    IF journaled AND k=0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Hunt generation changed'; END IF;
    IF k>0 AND JSON_EXTRACT(entry,'$.reset')=1 THEN
      UPDATE godogs_beast SET hp=IF(kind=3 AND IF(scene_owned,
          COALESCE(JSON_EXTRACT(entry,'$.retired'),0)=1,entry_stage>=4),0,max_hp),
        life_id=life_id+1,last_by=0,last_hit=0 WHERE beast_id=creature;
      IF k=3 AND entry_stage IN (2,3) THEN
        SET entry_stage=2,elite_life=generation+1;
        UPDATE godogs_bounty SET stage=2,beast_life=elite_life,note='精英已回巢，请重新参与' WHERE hunt_id=job_id;
      END IF;
    ELSEIF k>0 THEN
      SET person=JSON_EXTRACT(entry,'$.victim'),body_life=JSON_EXTRACT(entry,'$.vlife'),
          damage=JSON_EXTRACT(entry,'$.damage'),outcome=JSON_EXTRACT(entry,'$.guard'),health=0;
      IF k=3 AND generation=elite_life AND entry_stage=2 AND owner_no=person
          AND owner_life=body_life AND outcome BETWEEN 2 AND 4 THEN
        SET entry_stage=3;
        UPDATE godogs_bounty SET stage=3,note='已参与，留在活动区等待击败' WHERE hunt_id=job_id;
      END IF;
      IF JSON_EXTRACT(entry,'$.hp')=0 THEN
        IF JSON_EXTRACT(versions,CONCAT('$."',person,'"')) IS NULL THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Hunt death guard missing';
        END IF;
        SET event_key=at_ms*100+MOD(creature,10),payment_id=REPLACE(UUID(),'-','');
        UPDATE godogs_m5_life SET hp=0,last_attacker=creature,last_hit=event_key,hit_ms=at_ms
          WHERE character_id=person AND life_id=body_life AND hp>0;
        IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Hunt victim life changed'; END IF;
        CALL godogs_m5_where(actors_in,person,xp,zp,present);
        CALL godogs_m5_fall(person,body_life,creature,zone,at_ms,xp,zp,payment_id,relic);
        UPDATE phase6_player.player_owner_guard SET asset_version=asset_version+1 WHERE character_id=person;
        IF NOT scene_owned THEN CALL godogs_legacy_escort_death(person,zone,at_ms,versions); END IF;
      END IF;
    END IF;
  END WHILE;
  SET idx=0;
  WHILE idx<COALESCE(JSON_LENGTH(contacts),0) DO
    SET entry=JSON_EXTRACT(contacts,CONCAT('$[',idx,']')),idx=idx+1;
    SET creature=JSON_EXTRACT(entry,'$.victim'),generation=JSON_EXTRACT(entry,'$.vlife'),
        damage=JSON_EXTRACT(entry,'$.damage'),current_hp=0;
    IF creature>=900000000 AND damage>0 THEN
      SET k=0;
      SELECT kind INTO k FROM godogs_beast
        WHERE beast_id=creature AND life_id=generation AND space_id=zone AND hp>0 FOR UPDATE;
      IF k=0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Hunt beast life changed'; END IF;
      IF k=3 AND entry_stage=2 AND generation=elite_life AND owner_no=who THEN
        SET entry_stage=3;
        UPDATE godogs_bounty SET stage=3,note='已参与，留在活动区等待击败' WHERE hunt_id=job_id;
      END IF;
      IF JSON_EXTRACT(entry,'$.hp')=0 THEN
        UPDATE godogs_beast SET hp=0,last_hit=rid,last_by=who,next_ms=at_ms+IF(k=4,90000,32000)
          WHERE beast_id=creature;
        CALL godogs_hunt_drop(creature,generation,who,zone,at_ms,
          ROUND(JSON_EXTRACT(entry,'$.vx')*100),ROUND(JSON_EXTRACT(entry,'$.vz')*100),k,dead_id);
        IF k=3 AND generation=elite_life AND entry_stage IN (2,3) THEN SET won=TRUE; END IF;
      ELSE
        SET dead_id=0;
      END IF;
      -- 非致死参与只用真实血量作为历史命中值。旧日志的存活标志不是剩余血量。
      IF dead_id OR JSON_EXTRACT(entry,'$.actual_hp') IS NOT NULL THEN
        SET current_hp=COALESCE(JSON_EXTRACT(entry,'$.actual_hp'),0),
            outcome=COALESCE(JSON_EXTRACT(entry,'$.result'),0);
        SET hit_list=JSON_ARRAY_APPEND(hit_list,'$',JSON_OBJECT('victim_id',creature,'victim_life',generation,
          'victim_hp',current_hp,'damage',damage,'hit_result',outcome,'remains',dead_id));
        IF NOT COALESCE(JSON_EXTRACT(result_in,'$.victim_id'),0) THEN
          SET result_in=JSON_SET(result_in,'$.victim_id',creature,'$.victim_life',generation,
            '$.victim_hp',current_hp,'$.damage',damage,'$.hit_result',outcome);
        END IF;
      END IF;
    END IF;
  END WHILE;
  SET result_in=JSON_SET(result_in,'$.hits',CAST(hit_list AS JSON));
  IF NOT needs_bounty THEN LEAVE hunt_step; END IF;
  IF won AND entry_stage=3 AND eligible THEN
    IF JSON_EXTRACT(versions,CONCAT('$."',owner_no,'"')) IS NULL THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Hunt payee unavailable';
    END IF;
    SELECT asset_version+1 INTO pay_ver FROM phase6_player.player_owner_guard
      WHERE character_id=owner_no FOR UPDATE;
    SET payment_id=REPLACE(UUID(),'-','');
    UPDATE godogs_bounty SET stage=4,payment=payment_id,next_ms=at_ms+30000,note='精英已击败，赏金已到账'
      WHERE hunt_id=job_id AND stage=3 AND payment IS NULL;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Hunt changed'; END IF;
    CALL godogs_m3_post(owner_no,payment_id,pay_ver,'REWARD','CURRENCY',1,prize);
    UPDATE phase6_player.player_owner_guard SET asset_version=pay_ver WHERE character_id=owner_no;
  ELSEIF won THEN
    UPDATE godogs_bounty SET stage=5,next_ms=at_ms+30000,
      note=IF(entry_stage=2,'未有效参与，未获得赏金','击败时已离开区域，未获得赏金') WHERE hunt_id=job_id;
  ELSEIF entry_stage IN (2,3) AND EXISTS(SELECT 1 FROM godogs_m5_life
      WHERE character_id=owner_no AND life_id=owner_life AND hp=0) THEN
    -- 本步没有同时击败精英，后续请求不能沿用本次死亡前的资格。
    UPDATE godogs_bounty SET stage=5,next_ms=at_ms+30000,note='接单人已死亡'
      WHERE hunt_id=job_id;
  END IF;
END//

-- GameWorker 恢复时分批重建原单索引。分页只按主键前进，结果顺序不影响游标。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_history(
    IN who BIGINT UNSIGNED, IN after_seq BIGINT UNSIGNED, IN page_limit INT)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  -- ExecuteWorldScalar 的单行返回缓冲为 64 KiB，保留完整的 64 位编号。
  SET page_limit=GREATEST(1,LEAST(256,page_limit));
  SELECT JSON_OBJECT('next',COALESCE(MAX(p.seq),after_seq),
    'rows',COALESCE(JSON_ARRAYAGG(JSON_OBJECT('seq',p.seq,'who',p.character_id,
      'rid',p.request_id,'op',p.action_id)),JSON_ARRAY()))
    FROM (SELECT seq,character_id,request_id,action_id FROM godogs_m3_order
          WHERE seq>after_seq AND (who=0 OR character_id=who)
          ORDER BY seq LIMIT page_limit) p;
END//

-- 只返回旧单的判定和请求身份。生命、背包等当前视图仍由所属 Scene 提供。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_order(IN who BIGINT UNSIGNED, IN rid BIGINT UNSIGNED)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SELECT COALESCE((SELECT JSON_OBJECT(
      'request_id',request_id,'op',action_id,'ok',applied+0,'reason',reason,'space_id',space_id,
      'receipt_id',request_id,'receipt_op',action_id,'receipt_at_ms',accepted_ms,
      'receipt_qty',actual_qty,'receipt_balance',balance_after,
      'qty',requested_qty,'slot',requested_slot,'tool_id',requested_tool,
      'wire',COALESCE(JSON_UNQUOTE(JSON_EXTRACT(market_request,'$.wire')),''),
      'life_id',COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(market_request,'$.life')) AS UNSIGNED),0),
      'skill_root',COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(market_request,
        IF(action_id IN (50,51),'$.skill_root','$.contract'))) AS UNSIGNED),0),
      'victim_id',COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(display_result,'$.victim_id')) AS UNSIGNED),0),
      'victim_life',COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(display_result,'$.victim_life')) AS UNSIGNED),0),
      'victim_hp',COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(display_result,'$.victim_hp')) AS UNSIGNED),0),
      'damage',COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(display_result,'$.damage')) AS UNSIGNED),0),
      'hit_result',COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(display_result,'$.hit_result')) AS UNSIGNED),0),
      'hits',COALESCE(JSON_EXTRACT(display_result,'$.hits'),JSON_ARRAY()))
    FROM (SELECT request_id,action_id,applied,reason,space_id,accepted_ms,actual_qty,balance_after,
              requested_qty,requested_slot,requested_tool,market_request,
              IFNULL(JSON_EXTRACT(combat_result,'$.receipt'),combat_result) AS display_result
            FROM godogs_m3_order WHERE character_id=who AND request_id=rid) original_order),
    JSON_OBJECT('request_id',rid,'pending',EXISTS(SELECT 1 FROM godogs_combat_member m
      JOIN godogs_combat_inbox i ON i.seq=m.seq
      WHERE m.category=1 AND m.source_id=who AND m.request_id=rid AND NOT i.applied)+0,
      'recorded_segment',COALESCE((SELECT m.request_id FROM godogs_combat_member m
        WHERE m.category=1 AND m.source_id=who AND m.root_id=rid AND rid>0 LIMIT 1),0)));
END//

-- 受理时已验证归属。执行时依然按角色号取锁，但重连或离线不能取消已接收的奖励。
-- 独立成长只写单调分数，故不占资产锁。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_versions(
  IN receipt BIGINT UNSIGNED, OUT versions JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE person,revision,life_count BIGINT UNSIGNED DEFAULT 0;
  DECLARE done BOOLEAN DEFAULT FALSE;
  DECLARE recipients CURSOR FOR
    SELECT subject_id FROM godogs_combat_subject WHERE seq=receipt AND kind=1 ORDER BY subject_id;
  DECLARE CONTINUE HANDLER FOR NOT FOUND SET done=TRUE;
  SELECT COALESCE(JSON_OBJECTAGG(CAST(subject_id AS CHAR),0),JSON_OBJECT())
    INTO versions FROM godogs_combat_subject WHERE seq=receipt AND kind=5;
  OPEN recipients;
  lock_actors: LOOP
    FETCH recipients INTO person;
    IF done THEN LEAVE lock_actors; END IF;
    SET revision=NULL;
    SELECT asset_version INTO revision FROM phase6_player.player_owner_guard
      WHERE character_id=person FOR UPDATE;
    IF revision IS NULL THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat actor unavailable'; END IF;
    -- 和资产守卫同序锁住生命。合同收款人可能没有现场角色，由具体事件验证生命要求。
    SELECT COUNT(*) INTO life_count FROM godogs_m5_life WHERE character_id=person FOR UPDATE;
    SET versions=JSON_SET(versions,CONCAT('$."',person,'"'),revision);
  END LOOP;
  CLOSE recipients;
END//

-- 仅由整组事务调用。先核对全部原生命和装备，再按同一版本扣费。
-- 世界事件在玩家击杀兽群前落地，使同刻已经成立的怪物攻击仍能核实原代次。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_visit(
  IN phase_no INT, IN target BIGINT UNSIGNED, IN instant BIGINT UNSIGNED,
  IN versions JSON, IN command_in JSON, IN business CHAR(32))
SQL SECURITY INVOKER
visit_member: BEGIN
  DECLARE life_no,ver,acct,who,sess,rid,quoted,tool_in BIGINT UNSIGNED DEFAULT 0;
  DECLARE contacts,events,details,intent,blank,practice,scene_in,choices JSON;
  DECLARE why VARCHAR(96) CHARACTER SET utf8mb4 DEFAULT '';
  DECLARE has_hunt,lethal,scene_owned BOOLEAN DEFAULT FALSE;
  DECLARE actual,funds,kind_now,grip,loaded_now,capacity_now,op,qty,slot_in INT DEFAULT 0;
  SET who=JSON_EXTRACT(command_in,'$.who'),acct=JSON_EXTRACT(command_in,'$.acct'),
      sess=JSON_EXTRACT(command_in,'$.sess'),rid=JSON_EXTRACT(command_in,'$.rid'),
      op=JSON_EXTRACT(command_in,'$.op');
  SET scene_in=JSON_SET(JSON_EXTRACT(command_in,'$.facts'),'$.journal',1),
      scene_owned=COALESCE(JSON_EXTRACT(scene_in,'$.world'),0)=1,
      intent=JSON_EXTRACT(command_in,'$.intent'),qty=JSON_EXTRACT(command_in,'$.qty'),
      quoted=JSON_EXTRACT(command_in,'$.quoted'),tool_in=JSON_EXTRACT(command_in,'$.tool'),
      slot_in=JSON_EXTRACT(command_in,'$.slot'),choices=JSON_EXTRACT(command_in,'$.choices'),
      life_no=COALESCE(JSON_EXTRACT(scene_in,'$.life'),0),
      practice=COALESCE(JSON_EXTRACT(scene_in,'$.practice'),JSON_ARRAY()),
      contacts=COALESCE(JSON_EXTRACT(scene_in,'$.hits'),JSON_ARRAY()),
      events=COALESCE(JSON_EXTRACT(scene_in,'$.hunt'),JSON_ARRAY()),
      details=JSON_OBJECT(),blank=JSON_ARRAY(0,0,0,0);
  IF phase_no=5 THEN
    IF JSON_LENGTH(practice)>0 THEN CALL godogs_apply_practice(practice,instant,versions); END IF;
    LEAVE visit_member;
  END IF;
  IF op=-3 THEN LEAVE visit_member; END IF;
  SET ver=JSON_EXTRACT(versions,CONCAT('$."',who,'"')),
      why=COALESCE(LEFT(JSON_UNQUOTE(JSON_EXTRACT(command_in,'$.reason')),96),''),
      actual=COALESCE(JSON_EXTRACT(scene_in,'$.actual'),0);
  IF phase_no=1 THEN
    -- 核对受击者的原生命，同时读取乙方原装备，不能先把乙方武器转入遗物。
    IF EXISTS(SELECT 1 FROM JSON_TABLE(IF(op=-2,events,contacts),'$[*]' COLUMNS(
          person BIGINT UNSIGNED PATH '$.victim',body_life BIGINT UNSIGNED PATH '$.vlife',
          health INT PATH '$.hp')) h
        LEFT JOIN godogs_m5_life l ON l.character_id=h.person AND l.life_id=h.body_life AND l.hp>0
        WHERE h.person<900000000 AND h.health=0 AND l.character_id IS NULL) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat victim life changed';
    END IF;
    IF op=-2 THEN
      IF EXISTS(SELECT 1 FROM godogs_world_event WHERE space_id=target AND request_id=rid FOR UPDATE) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat world order conflict';
      END IF;
      LEAVE visit_member;
    END IF;
    IF NOT EXISTS(SELECT 1 FROM phase6_player.player_character
          WHERE character_id=who AND account_id=acct FOR SHARE)
        OR EXISTS(SELECT 1 FROM phase6_player.asset_operation
          WHERE character_id=who AND request_id=rid)
        OR EXISTS(SELECT 1 FROM godogs_m3_order
          WHERE character_id=who AND request_id=rid FOR UPDATE) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat actor or order mismatch';
    END IF;
    IF ver IS NULL OR NOT EXISTS(SELECT 1 FROM godogs_m5_life
            WHERE character_id=who AND life_id=life_no AND hp>0 FOR UPDATE) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat source life changed';
    END IF;
    IF op IN (42,44) THEN
      SELECT active_slot INTO grip FROM godogs_m3_bag WHERE character_id=who FOR UPDATE;
      SELECT t.kind,t.loaded INTO kind_now,loaded_now FROM godogs_m3_tool t
        WHERE t.tool_id=tool_in AND t.owner_id=who AND t.slot_no=slot_in
          AND t.relic_id IS NULL AND NOT t.retired FOR UPDATE;
      IF kind_now NOT BETWEEN 7 AND 10 OR grip<>slot_in OR grip=0 OR
          loaded_now<>COALESCE(JSON_EXTRACT(scene_in,'$.loaded_before'),loaded_now) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat equipment changed';
      END IF;
      IF op=42 AND loaded_now<=0 THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat magazine empty';
      END IF;
      IF op=44 THEN
        SELECT capacity INTO capacity_now FROM godogs_m3_catalog WHERE space_id=target AND kind=kind_now;
        IF actual<=0 OR loaded_now+actual>capacity_now THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat reload conflict';
        END IF;
      END IF;
    END IF;
    IF op=45 AND actual NOT BETWEEN 1 AND 45 THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat heal invalid';
    END IF;
    IF op IN (44,45) AND NOT EXISTS(SELECT 1 FROM godogs_m3_stock
          WHERE owner_id=who AND box_id=0 AND kind=IF(op=44,6,7)
            AND units>=IF(op=44,actual,1) FOR UPDATE) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat stock changed';
    END IF;
  ELSEIF phase_no=2 THEN
    IF op=42 THEN
      UPDATE godogs_m3_tool SET loaded=loaded-1 WHERE tool_id=tool_in;
      CALL godogs_m3_post(who,business,ver+1,'USE','ITEM',3109,-1);
    ELSEIF op=44 THEN
      CALL godogs_m3_consume(who,0,6,actual);
      UPDATE godogs_m3_tool SET loaded=loaded+actual WHERE tool_id=tool_in;
    ELSEIF op=45 THEN
      CALL godogs_m3_consume(who,0,7,1);
      CALL godogs_m3_post(who,business,ver+1,'USE','ITEM',3110,-1);
      UPDATE godogs_m5_life SET healed_total=healed_total+actual,hit_ms=instant WHERE character_id=who;
    END IF;
    IF op IN (42,44,45) THEN
      UPDATE phase6_player.player_owner_guard SET asset_version=asset_version+1 WHERE character_id=who;
    END IF;
  ELSE
    IF op=-2 THEN
      IF JSON_LENGTH(events)>0 THEN
        SET scene_in=JSON_SET(scene_in,'$.hits',JSON_ARRAY());
        CALL godogs_hunt(0,target,rid,op,instant,scene_in,versions,details,why);
      END IF;
      IF scene_owned THEN CALL godogs_scene_apply(target,instant,scene_in,versions); END IF;
      INSERT INTO godogs_world_event(space_id,request_id,accepted_ms) VALUES(target,rid,instant);
      LEAVE visit_member;
    END IF;

    SELECT COALESCE(MAX(h.kind_no>0 AND (h.kind_no=3 OR h.hp_after=0)),0),
           COALESCE(MAX(h.hp_after=0),0)
      INTO has_hunt,lethal FROM JSON_TABLE(contacts,'$[*]' COLUMNS(
        kind_no INT PATH '$.kind',hp_after INT PATH '$.hp')) h;
    IF lethal THEN
      CALL godogs_apply_falls(who,target,rid,instant,business,scene_in,versions,details);
    END IF;
    IF has_hunt THEN
      SET scene_in=JSON_SET(scene_in,'$.hunt',JSON_ARRAY());
      CALL godogs_hunt(who,target,rid,op,instant,scene_in,versions,details,why);
    END IF;
    IF scene_owned THEN CALL godogs_scene_apply(target,instant,scene_in,versions); END IF;
    -- 精英参与持久化独立原单，使换代和日志回收不依赖上一批的执行进度。
    IF op BETWEEN 37 AND 39 THEN
      SET actual=COALESCE(JSON_EXTRACT(scene_in,'$.actual'),0),
          details=JSON_SET(details,'$.contract',JSON_EXTRACT(scene_in,'$.contract'));
    END IF;
    IF lethal OR has_hunt THEN SET actual=COALESCE(JSON_EXTRACT(details,'$.damage'),0); END IF;
    -- 原始结算明细保留死亡与遗物。完整触点仅供展示，普通受击不进入依赖或资产锁。
    IF JSON_TYPE(JSON_EXTRACT(scene_in,'$.receipt'))='OBJECT' THEN
      SET details=JSON_SET(details,'$.receipt',JSON_EXTRACT(scene_in,'$.receipt')),
          actual=COALESCE(CAST(JSON_EXTRACT(scene_in,'$.receipt.damage') AS SIGNED),actual);
    END IF;
    SELECT quantity INTO funds FROM phase6_player.asset_balance
      WHERE character_id=who AND asset_kind='CURRENCY' AND asset_id=1;
    INSERT INTO godogs_m3_order(character_id,request_id,operation_id,space_id,session_epoch,
        action_id,requested_qty,preview_version,requested_tool,requested_slot,requested_items,
        applied,reason,accepted_ms,price_version,since_ms,unit_price,actual_qty,amount,
        balance_after,cargo_version,box_id,affected_tool,receipt_items,receipt_prices,
        market_request,combat_result)
      VALUES(who,rid,business,target,sess,op,qty,quoted,tool_in,slot_in,choices,
        1,why,instant,0,0,0,actual,0,funds,0,0,tool_in,blank,blank,intent,details);
  END IF;
END//

-- 一条收件只有一笔事务。任一成员核验或执行失败，双方扣费、遗物和全部原单一起回滚。
CREATE PROCEDURE IF NOT EXISTS godogs_combat_execute(IN receipt BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE instant,acct,who,sess,target,rid BIGINT UNSIGNED DEFAULT 0;
  DECLARE versions,command_in,entries,entry,business_ids JSON;
  DECLARE business CHAR(32) CHARACTER SET ascii;
  DECLARE complete_in BOOLEAN DEFAULT FALSE;
  DECLARE op,member_op,phase_no,idx INT DEFAULT 0;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT account_id,character_id,session_epoch,space_id,request_id,action_id,accepted_ms,decision,applied
    INTO acct,who,sess,target,rid,op,instant,command_in,complete_in
    FROM godogs_combat_inbox WHERE seq=receipt FOR UPDATE;
  IF rid=0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat receipt missing'; END IF;
  IF NOT complete_in THEN
    IF EXISTS(SELECT 1 FROM godogs_combat_subject a JOIN godogs_combat_subject b
        ON b.kind=a.kind AND b.subject_id=a.subject_id AND b.seq<a.seq WHERE a.seq=receipt AND a.kind<>5) THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat predecessor pending';
    END IF;
    CALL godogs_combat_versions(receipt,versions);
    SET entry=JSON_SET(JSON_REMOVE(command_in,'$.peers'),
        '$.acct',acct,'$.who',who,'$.sess',sess,'$.rid',rid,'$.op',op),
        entries=JSON_MERGE_PRESERVE(JSON_ARRAY(CAST(entry AS JSON)),
          COALESCE(JSON_EXTRACT(command_in,'$.peers'),JSON_ARRAY())),
        business_ids=JSON_ARRAY(),phase_no=1;
    -- 第 1 轮核对原状态，第 2 轮统一扣费，第 3、4 轮处理怪物和玩家，
    -- 第 5 轮合并熟练度。慢掉落不会提前占住独立的熟练度行。
    WHILE phase_no<=5 DO
      SET idx=0;
      members_loop: WHILE idx<JSON_LENGTH(entries) DO
        SET entry=JSON_EXTRACT(entries,CONCAT('$[',idx,']')),
            member_op=JSON_EXTRACT(entry,'$.op');
        IF phase_no=1 THEN
          SET business_ids=JSON_ARRAY_APPEND(business_ids,'$',REPLACE(UUID(),'-',''));
        END IF;
        SET business=JSON_UNQUOTE(JSON_EXTRACT(business_ids,CONCAT('$[',idx,']'))),idx=idx+1;
        IF (phase_no=3 AND member_op<>-2) OR (phase_no=4 AND member_op<=0)
            OR (phase_no=2 AND member_op NOT IN (42,44,45))
            OR (phase_no=5 AND COALESCE(JSON_LENGTH(entry,'$.facts.practice'),0)=0) THEN
          ITERATE members_loop;
        END IF;
        CALL godogs_combat_visit(phase_no,target,instant,versions,entry,business);
      END WHILE;
      SET phase_no=phase_no+1;
    END WHILE;
    DELETE FROM godogs_combat_subject WHERE seq=receipt;
    UPDATE godogs_combat_inbox SET applied=TRUE,retry_ms=0 WHERE seq=receipt AND NOT applied;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat receipt changed'; END IF;
    UPDATE godogs_combat_capacity SET pending_count=pending_count-1
      WHERE space_id=target AND growth=(op=-3) AND pending_count>0;
    IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat pending mismatch'; END IF;
  END IF;
  COMMIT;
  SELECT JSON_OBJECT('request_id',rid,'ok',1,'duplicate',complete_in+0);
END//

-- 公开怪物不带他人委托详情。到期后下一轮再次可接，不重置已经入账的流水。
CREATE PROCEDURE IF NOT EXISTS godogs_hunt_view(
  IN who BIGINT UNSIGNED, IN zone BIGINT UNSIGNED, IN at_ms BIGINT UNSIGNED,
  IN facts JSON, INOUT reply_in JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE job_no,holder,expires,ready_ms BIGINT UNSIGNED DEFAULT 0;
  DECLARE display_state,prize INT DEFAULT 0;
  DECLARE message_text_in VARCHAR(96) CHARACTER SET utf8mb4 DEFAULT '';
  DECLARE fauna JSON;
  SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT('entity_id',beast_id,'life_id',life_id,'kind',kind,'hp',hp,
      'max_hp',max_hp,'hit_id',last_hit,'last_by',last_by,'next_ms',next_ms)),JSON_ARRAY())
    INTO fauna FROM godogs_beast WHERE space_id=zone;
  SELECT hunt_id,hunter,stage,deadline_ms,next_ms,reward,note
    INTO job_no,holder,display_state,expires,ready_ms,prize,message_text_in
    FROM godogs_bounty WHERE space_id=zone ORDER BY hunt_id DESC LIMIT 1;
  IF job_no=0 OR (display_state IN (4,5) AND ready_ms<=at_ms AND
      NOT EXISTS(SELECT 1 FROM godogs_beast WHERE space_id=zone AND kind=3 AND hp>0)) THEN
    SET display_state=0,message_text_in='弯道精英委托可接取',expires=0,ready_ms=0;
  ELSEIF holder<>who THEN
    SET display_state=6,message_text_in='本轮已有人接取',expires=0;
  ELSEIF display_state IN (2,3) AND POW(JSON_EXTRACT(facts,'$.x')-40,2)+POW(JSON_EXTRACT(facts,'$.z')-112,2)>1225 THEN
    SET message_text_in='已离开结算区域，请返回精英附近';
  END IF;
  SET reply_in=JSON_SET(reply_in,'$.beasts',CAST(fauna AS JSON),'$.hunt_id',job_no,'$.hunt_status',display_state,
    '$.hunt_until',expires,'$.hunt_ready',ready_ms,'$.bounty',IF(job_no=0,300,prize),'$.hunt_note',message_text_in);
END//

-- 个人原单、装备、车仓和公开动作有各自的变更来源。除本人资产写权和版本外，
-- 旁人撬锁、雇主支付等也能留下零金额流水，不能只依赖余额或资产版本。
CREATE PROCEDURE IF NOT EXISTS godogs_view_revision(IN who BIGINT UNSIGNED, OUT revision_out TEXT)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  SELECT CONCAT('v:',g.player_owner_epoch,':',g.asset_version,':',
      COALESCE((SELECT MAX(seq) FROM godogs_m3_order WHERE stall_owner=who AND applied),0),':',
      COALESCE((SELECT MAX(seq) FROM godogs_m5_cash WHERE who_id=who),0),':t:',
      (SELECT CONCAT_WS(',',COALESCE(MAX(IF(family=4,last_ms,0)),0),
          COALESCE(MAX(IF(family=5,last_ms,0)),0),COALESCE(MAX(IF(family=6,last_ms,0)),0),
          COALESCE(MAX(IF(family=7,last_ms,0)),0))
        FROM godogs_combat_mastery WHERE character_id=who),
      (SELECT CONCAT(':c:',hit_ms,':a:',healed_total) FROM godogs_m5_life WHERE character_id=who))
    INTO revision_out FROM phase6_player.player_owner_guard g WHERE g.character_id=who;
END//

-- 短读和全量重建共用同一资格与维护判定，在调用者的一致快照下运行。
-- 仅缺初始数据、资格无效或确需推进业务时返回空值。资格无效仍需写路径复核。
CREATE PROCEDURE IF NOT EXISTS godogs_view_seed(
  IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN sess BIGINT UNSIGNED,
  IN target BIGINT UNSIGNED, IN worker VARCHAR(96), IN owner_epoch_in BIGINT UNSIGNED,
  IN rid BIGINT UNSIGNED, IN instant BIGINT UNSIGNED, OUT seed JSON)
READS SQL DATA SQL SECURITY INVOKER
BEGIN
  DECLARE refill BIGINT UNSIGNED DEFAULT 0;
  DECLARE seats,remaining_now INT DEFAULT 0;
  DECLARE result_now JSON;
  SET seed=NULL;
  read_step: BEGIN
    IF sess=0 OR rid=0 OR target NOT IN (101,102) THEN LEAVE read_step; END IF;
    SELECT 1,m.remaining,m.refill_ms,JSON_OBJECT(
        'request_id',rid,'space_id',target,'market_time_ms',instant,
        'life_id',l.life_id,'hp',l.hp,'last_hit',l.last_hit,
        'mine_left',m.remaining,'mine_wait_ms',IF(m.refill_ms>instant,m.refill_ms-instant,0),
        'cargo_version',v.cargo_version,'vehicle_space_id',v.space_id,
        'locked',v.door_locked+0,'owner_id',v.owner_id,
        'price_version',(SELECT price_version FROM godogs_m3_price
          WHERE since_ms<=instant ORDER BY since_ms DESC LIMIT 1),
        'receipt_id',COALESCE((SELECT request_id FROM godogs_m3_order
          WHERE character_id=who AND applied AND action_id IN (9,10) ORDER BY seq DESC LIMIT 1),0))
      INTO seats,remaining_now,refill,result_now
      FROM phase6_player.player_owner_guard g
      JOIN phase6_player.player_character c ON c.character_id=g.character_id
      JOIN admission_seat a ON a.character_id=g.character_id
      JOIN space_guard s ON s.space_id=a.space_id
      JOIN godogs_m5_life l ON l.character_id=g.character_id
      JOIN godogs_m3_bag b ON b.character_id=g.character_id
      JOIN godogs_m3_mine m ON m.space_id=a.space_id
      JOIN godogs_m3_vehicle v ON v.vehicle_id=701
      WHERE g.character_id=who AND g.active AND g.owner_instance_id=worker
        AND c.account_id=acct AND c.session_epoch=sess AND c.has_session
        AND a.account_id=acct AND a.session_epoch=sess AND a.has_avatar AND a.state='ACTIVE'
        AND a.space_id=target AND a.worker_instance_id=worker AND a.owner_epoch=owner_epoch_in
        AND s.worker_instance_id=worker AND s.owner_epoch=owner_epoch_in AND s.pending_transfer IS NULL
        AND NOT EXISTS(SELECT 1 FROM godogs_disconnect WHERE character_id=who)
        AND NOT EXISTS(SELECT 1 FROM avatar_transfer WHERE active_character=who);
    IF seats=0 OR (remaining_now=0 AND refill>0 AND refill<=instant) THEN LEAVE read_step; END IF;

    -- 现场推进合同、委托和重生。首次创建兽群仍经完整授权的初始化事务。
    IF (SELECT COUNT(*) FROM godogs_beast WHERE space_id=target)<>4 THEN LEAVE read_step; END IF;
    SET seed=result_now;
  END;
END//

-- op0 的短读只提供同一数据库时刻下的版本和变化字段。场景用当前绑定的完整私有
-- 投影拼装答复。若缺少初始数据、需要业务维护或重建完整投影，则只返回请求号。
CREATE PROCEDURE IF NOT EXISTS godogs_player_view(
  IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN sess BIGINT UNSIGNED,
  IN target BIGINT UNSIGNED, IN worker VARCHAR(96), IN owner_epoch_in BIGINT UNSIGNED,
  IN rid BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE instant BIGINT UNSIGNED DEFAULT 0;
  DECLARE revision_now TEXT;
  DECLARE result_now,boxes,entries,remains_now JSON;
  DECLARE ready_to_read BOOLEAN DEFAULT FALSE;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;

  -- 连接默认 READ COMMITTED。只切换这次事务，结束后原写请求仍按原隔离级别运行。
  SET TRANSACTION ISOLATION LEVEL REPEATABLE READ;
  START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY;
  SET instant=CAST(UNIX_TIMESTAMP(SYSDATE(3))*1000 AS UNSIGNED);
  read_step: BEGIN
    CALL godogs_view_seed(acct,who,sess,target,worker,owner_epoch_in,rid,instant,result_now);
    IF result_now IS NULL THEN LEAVE read_step; END IF;
    CALL godogs_view_revision(who,revision_now);
    SET result_now=JSON_SET(result_now,'$.scene_facts',revision_now,'$.ok',1);
    -- 约定上限之外不截断：改由原过程按观察者的实时距离取最近 16 份。
    SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT('remains_id',r.relic_id,'version',r.relic_version,
            'x',r.x_cm,'z',r.z_cm)),JSON_ARRAY())
      INTO remains_now FROM (SELECT relic_id,relic_version,x_cm,z_cm FROM godogs_m5_relic
        WHERE space_id=target AND NOT emptied LIMIT 17) r;
    IF JSON_LENGTH(remains_now)>16 THEN LEAVE read_step; END IF;
    SET result_now=JSON_SET(result_now,'$.remains',CAST(remains_now AS JSON));
    IF EXISTS(SELECT 1 FROM godogs_m3_box WHERE ground_space=target
          OR (ground_space IS NOT NULL AND owner_id=who)) THEN
      CALL godogs_m4_directory(who,target,boxes,entries);
      SET result_now=JSON_SET(result_now,'$.market_boxes',CAST(boxes AS JSON));
    END IF;
    -- 普通命中与格挡均可在不增加资产版本的情况下推进熟练度。
    SET result_now=JSON_SET(result_now,'$.mastery',(SELECT JSON_ARRAY(
        COALESCE(MAX(IF(family=4,score,0)),0),COALESCE(MAX(IF(family=5,score,0)),0),
        COALESCE(MAX(IF(family=6,score,0)),0),COALESCE(MAX(IF(family=7,score,0)),0))
        FROM godogs_combat_mastery WHERE character_id=who));
    CALL godogs_hunt_view(who,target,instant,JSON_OBJECT(),result_now);
    SET ready_to_read=TRUE;
  END;
  COMMIT;
  IF ready_to_read THEN
    SELECT result_now;
  ELSE
    SELECT JSON_OBJECT('request_id',rid);
  END IF;
END//

CREATE PROCEDURE IF NOT EXISTS godogs_trade(
  IN acct BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN sess BIGINT UNSIGNED,
  IN target BIGINT UNSIGNED, IN worker VARCHAR(96), IN owner_epoch_in BIGINT UNSIGNED,
  IN rid BIGINT UNSIGNED, IN op INT, IN qty INT, IN quoted BIGINT UNSIGNED,
  IN scene_valid INT, IN tool_in BIGINT UNSIGNED, IN slot_in INT, IN choices JSON,
  IN site_in INT, IN source_box BIGINT UNSIGNED, IN source_version BIGINT UNSIGNED,
  IN mat_in INT, IN ask_in INT, IN cargo_in BIGINT UNSIGNED, IN vehicle_owner_in BIGINT UNSIGNED,
  IN cargo_version_in BIGINT UNSIGNED, IN placement_in BIGINT UNSIGNED, IN scene_reason TEXT,
  IN scene_in JSON)
SQL SECURITY INVOKER
trade_step: BEGIN
  DECLARE valid_owner,valid_user,valid_space,valid_seat BOOLEAN DEFAULT FALSE;
  DECLARE ver,instant,refill,price_id,price_ms BIGINT UNSIGNED DEFAULT 0;
  DECLARE cargo_owners,locked_versions,allocations,debits JSON;
  DECLARE observed_version,goods_owner,goods_ver BIGINT UNSIGNED DEFAULT 0;
  DECLARE owner_count,other_owners,allocated,debit_index INT DEFAULT 0;
  DECLARE debit_id CHAR(32) CHARACTER SET ascii;
  DECLARE held_sale BOOLEAN DEFAULT FALSE;
  DECLARE car_id,store_id,car_owner,car_space,car_version BIGINT UNSIGNED DEFAULT 0;
  DECLARE carried,box_key,used_box,gear_id BIGINT UNSIGNED DEFAULT 0;
  DECLARE initial_grant,business CHAR(32) CHARACTER SET ascii;
  DECLARE car_locked,accepted,old_request,has_claim,can_fit BOOLEAN DEFAULT FALSE;
  DECLARE funds,initial_money,truck_cost,buyback INT DEFAULT 0;
  DECLARE bag_limit,slot_limit,crate_mass,crate_limit,truck_limit,truck_slots INT DEFAULT 0;
  DECLARE deposit_limit,recharge,deposit_qty INT DEFAULT 0;
  DECLARE bag_qty,bag_mass,bag_slots_used,hand_qty,hand_mass,truck_qty,truck_count,truck_mass,dummy,unused_slots INT DEFAULT 0;
  DECLARE grip,gear_kind,gear_slot,gear_hp,gear_max,gear_repairs,gear_limit,gear_loss INT DEFAULT 0;
  DECLARE gear_asset INT DEFAULT 0;
  DECLARE slot_allowed,asset_owned BOOLEAN DEFAULT FALSE;
  DECLARE gear_cost,gear_mass,gear_fee,gear_yield,gear_silver,gear_gold,gear_gem INT DEFAULT 0;
  DECLARE beat_ms,hand_tool_mass,hand_yield,other_tool,item_code INT DEFAULT 0;
  DECLARE actual,paid,rate,units_i,weight_i,cost_i,i,parts_count,kind_count,parts_mass,only_kind INT DEFAULT 0;
  DECLARE total_due BIGINT DEFAULT 0;
  DECLARE requested,limit_items,bag_items,hand_items,truck_items,price_list,weights,stacks_list JSON;
  DECLARE shop,shop_prices,owned,template_item,items_out,prices_out,blank,source_items JSON;
  DECLARE ticket,ticket_version,ticket_ms,ticket_since BIGINT UNSIGNED DEFAULT 0;
  DECLARE ticket_action,ticket_units,ticket_price,ticket_paid,ticket_funds INT DEFAULT 0;
  DECLARE market_intent,market_boxes,market_entries JSON;
  DECLARE start_listing BOOLEAN DEFAULT FALSE;
  DECLARE seller,destination,truck_holder,beneficiary,new_box BIGINT UNSIGNED DEFAULT 0;
  DECLARE ticket_box,ticket_cargo,ticket_owner,ticket_recipient BIGINT UNSIGNED DEFAULT 0;
  DECLARE expected_life,current_life,remains,contract_in,job_out,victim,victim_life BIGINT UNSIGNED DEFAULT 0;

  DECLARE dead_by,hit_key,relic_origin,old_car_owner BIGINT UNSIGNED DEFAULT 0;
  DECLARE ammo_price INT DEFAULT 2;
  DECLARE medicine_price INT DEFAULT 25;
  DECLARE mark_price INT DEFAULT 60;
  DECLARE in_bag_6,in_bag_7,in_bag_8 INT DEFAULT 0;
  DECLARE training JSON;
  DECLARE px,pz,vx,vz,damage_in,victim_hp,health,death_px,death_pz INT DEFAULT 0;
  DECLARE death_text VARCHAR(256) CHARACTER SET utf8mb4 DEFAULT '';
  DECLARE reserved_cash BIGINT DEFAULT 0;
  DECLARE nearby_relics,history,combat,manifest JSON;
  DECLARE why VARCHAR(96) CHARACTER SET utf8mb4 DEFAULT '';
  DECLARE reply,seed JSON;
  DECLARE full_read,scene_owned,vehicle_write BOOLEAN DEFAULT FALSE;
  DECLARE decision_ms BIGINT UNSIGNED DEFAULT 0;
  DECLARE revision_now TEXT;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;

  -- 不允许调用方把只读查询隐式升级为写事务。-1 仅由服务端为初始化、
  -- 业务定时器和完整投影显式提交。野兽攻击和回巢已有独立的日志号。
  SET scene_owned=COALESCE(JSON_EXTRACT(scene_in,'$.world'),0)=1,
      decision_ms=COALESCE(CAST(JSON_EXTRACT(scene_in,'$.instant') AS UNSIGNED),0);
  IF op=0 THEN
    CALL godogs_player_view(acct,who,sess,target,worker,owner_epoch_in,rid);
    LEAVE trade_step;
  END IF;
  IF op=-1 THEN
    SET op=0,scene_in=JSON_SET(scene_in,'$.hunt',JSON_ARRAY());
    SET TRANSACTION ISOLATION LEVEL REPEATABLE READ;
    START TRANSACTION WITH CONSISTENT SNAPSHOT, READ ONLY;
    SET instant=CAST(UNIX_TIMESTAMP(SYSDATE(3))*1000 AS UNSIGNED);
    CALL godogs_view_seed(acct,who,sess,target,worker,owner_epoch_in,rid,instant,seed);
    SET full_read=seed IS NOT NULL;
    IF NOT full_read THEN COMMIT; END IF;
  END IF;
  SET blank=JSON_ARRAY(0,0,0,0),items_out=blank,prices_out=blank;
  SET requested=COALESCE(choices,JSON_ARRAY());
  -- 仅生命代次、合同和遗物编号来自客户端的意图。命中、伤害和坐标来自同一现场。
  SET expected_life=COALESCE(CAST(JSON_EXTRACT(scene_in,'$.life') AS UNSIGNED),0),
      contract_in=COALESCE(CAST(JSON_EXTRACT(scene_in,'$.contract') AS UNSIGNED),0),
      remains=COALESCE(CAST(JSON_EXTRACT(scene_in,'$.remains') AS UNSIGNED),0),
      victim=COALESCE(CAST(JSON_EXTRACT(scene_in,'$.victim') AS UNSIGNED),0),
      victim_life=COALESCE(CAST(JSON_EXTRACT(scene_in,'$.vlife') AS UNSIGNED),0),
      damage_in=COALESCE(CAST(JSON_EXTRACT(scene_in,'$.damage') AS SIGNED),-1),
      px=ROUND(JSON_EXTRACT(scene_in,'$.x')*100),pz=ROUND(JSON_EXTRACT(scene_in,'$.z')*100),
      vx=ROUND(JSON_EXTRACT(scene_in,'$.vx')*100),vz=ROUND(JSON_EXTRACT(scene_in,'$.vz')*100),
      combat=JSON_OBJECT();
  SET market_intent=JSON_OBJECT('site',site_in,'box',source_box,'ver',source_version,'kind',mat_in,
      'ask',ask_in,'cargo',cargo_in,'owner',vehicle_owner_in,'cargo_ver',cargo_version_in,
      'placement',placement_in,'life',expected_life,'contract',contract_in,'remains',remains);
  -- op9 的非零 tool_in 绑定本人手中指定的周转箱，不能降级为背包交付。
  SET held_sale=(op=9 AND tool_in>0),vehicle_write=op IN (2,3,7,8,10,13,14,24,34);
  -- 只预读锁序，避免在事务中提前建立读视图。版本和车上所有货主来自同一条查询。
  SET cargo_owners=JSON_ARRAY(who);
  IF op IN (8,10,34) THEN
    SELECT v.cargo_version,COALESCE((SELECT JSON_ARRAYAGG(b.owner_id)
      FROM godogs_m3_box b WHERE b.cargo_id=v.cargo_id AND b.in_use),JSON_ARRAY())
      INTO observed_version,cargo_owners FROM godogs_m3_vehicle v WHERE v.vehicle_id=701;
    SET cargo_owners=JSON_ARRAY_APPEND(cargo_owners,'$',who);
    IF op=34 THEN
      SET cargo_owners=JSON_ARRAY_APPEND(cargo_owners,'$',
        (SELECT owner_id FROM godogs_m3_vehicle WHERE vehicle_id=701));
    END IF;
  ELSEIF op IN (24,26) THEN
    -- 预读只决定守卫锁序。箱主、放置代次与实物仍在获得写权后共同核实。
    SET cargo_owners=JSON_ARRAY(who,COALESCE((SELECT owner_id FROM godogs_m3_box
      WHERE box_id=source_box AND ground_space=target AND ground_site=site_in),0));

  ELSEIF op=33 THEN SET cargo_owners=JSON_ARRAY(who,COALESCE((
      SELECT victim_id FROM godogs_m5_relic WHERE relic_id=remains AND space_id=target),0));
  END IF;
  IF NOT full_read THEN START TRANSACTION; END IF;
  work: BEGIN
    acquire_step: BEGIN
    -- 只有视图失效时，在同一只读事务内重建完整投影。禁止借此领取、复生或写资产。
    IF full_read THEN
      SELECT r.start_money,r.truck_price,r.bag_max_kg,r.bag_max_slots,
          r.box_mass,r.box_max_half,r.cargo_max_kg,r.cargo_max_boxes,
          v.vehicle_id,v.cargo_id,v.owner_id,v.space_id,v.cargo_version,v.door_locked,
          m.remaining,m.refill_ms,b.claimed,b.active_slot
        INTO initial_money,truck_cost,bag_limit,slot_limit,
          crate_mass,crate_limit,truck_limit,truck_slots,
          car_id,store_id,car_owner,car_space,car_version,car_locked,
          deposit_qty,refill,has_claim,grip
        FROM godogs_m3_rules r CROSS JOIN godogs_m3_vehicle v
          CROSS JOIN godogs_m3_mine m CROSS JOIN godogs_m3_bag b
        WHERE r.route_id=1 AND v.vehicle_id=701 AND m.space_id=target AND b.character_id=who;
      LEAVE acquire_step;
    END IF;
    -- 与市场事务同序，操作人及各箱货主按角色号去重升序取锁，再锁车仓。
    -- 原货主不必在线或仍在同一现场。只允许本 Player 拥有资产写权的角色参与扣货。
    CALL godogs_m5_lock(worker,cargo_owners,locked_versions);
    SET ver=CAST(JSON_EXTRACT(locked_versions,CONCAT('$."',who,'"')) AS UNSIGNED),
        valid_owner=ver IS NOT NULL;
    IF NOT valid_owner THEN
      SET why='角色归属已变化，请重新进入现场';
      LEAVE work;
    END IF;
    SELECT account_id=acct AND session_epoch=sess AND has_session INTO valid_user
      FROM phase6_player.player_character WHERE character_id=who FOR SHARE;
    SELECT worker_instance_id=worker AND owner_epoch=owner_epoch_in
      AND pending_transfer IS NULL INTO valid_space
      FROM space_guard WHERE space_id=target FOR SHARE;
    SELECT account_id=acct AND session_epoch=sess AND space_id=target AND has_avatar
      AND state='ACTIVE' AND worker_instance_id=worker AND owner_epoch=owner_epoch_in
      INTO valid_seat FROM admission_seat WHERE character_id=who FOR SHARE;
    IF NOT (valid_user AND valid_space AND valid_seat) OR sess=0 OR target NOT IN (101,102)
      OR EXISTS(SELECT 1 FROM godogs_disconnect WHERE character_id=who FOR SHARE)
      OR EXISTS(SELECT 1 FROM avatar_transfer WHERE active_character=who FOR SHARE) THEN
      SET why='角色正在恢复或交接，请稍后再试';
      LEAVE work;
    END IF;

    SELECT start_money,truck_price,bag_max_kg,bag_max_slots,
        box_mass,box_max_half,cargo_max_kg,cargo_max_boxes,mine_max,refill_seconds
      INTO initial_money,truck_cost,bag_limit,slot_limit,
        crate_mass,crate_limit,truck_limit,truck_slots,deposit_limit,recharge
      FROM godogs_m3_rules WHERE route_id=1 FOR SHARE;
    -- 只有改变车辆或货物的事务占用车仓。其他原单只需本次观察的版号。
    IF vehicle_write THEN
      SELECT vehicle_id,cargo_id,owner_id,space_id,cargo_version,door_locked
        INTO car_id,store_id,car_owner,car_space,car_version,car_locked
        FROM godogs_m3_vehicle WHERE vehicle_id=701 FOR UPDATE;
    ELSE
      SELECT cargo_version INTO car_version FROM godogs_m3_vehicle WHERE vehicle_id=701;
    END IF;
    IF op=4 THEN
      SELECT remaining,refill_ms INTO deposit_qty,refill
        FROM godogs_m3_mine WHERE space_id=target FOR UPDATE;
    ELSE
      SELECT remaining,refill_ms INTO deposit_qty,refill
        FROM godogs_m3_mine WHERE space_id=target;
    END IF;
    INSERT INTO godogs_m5_life(character_id) VALUES(who) ON DUPLICATE KEY UPDATE character_id=who;
    SELECT life_id,hp INTO current_life,health FROM godogs_m5_life WHERE character_id=who FOR UPDATE;
    SELECT grant_id,claimed,active_slot INTO initial_grant,has_claim,grip
      FROM godogs_m3_bag WHERE character_id=who FOR UPDATE;
    SELECT quantity INTO funds FROM phase6_player.asset_balance
      WHERE character_id=who AND asset_kind='CURRENCY' AND asset_id=1 FOR UPDATE;
    IF initial_grant IS NULL THEN
      SET initial_grant=REPLACE(UUID(),'-',''),ver=ver+1;
      INSERT INTO godogs_m3_bag(character_id,grant_id) VALUES(who,initial_grant);
      CALL godogs_m3_post(who,initial_grant,ver,'REWARD','CURRENCY',1,initial_money);
      UPDATE phase6_player.player_owner_guard SET asset_version=ver WHERE character_id=who;
      SET locked_versions=JSON_SET(locked_versions,CONCAT('$."',who,'"'),ver);
      SET funds=funds+initial_money;
    END IF;
    SELECT box_id INTO carried FROM godogs_m3_box WHERE held_by=who FOR UPDATE;
    END;
    -- 快照和原单仅需结尾的全量读取。收镐用 godogs_m3_fits 按真实堆叠复核容量。
    SET truck_items=blank;
    IF op NOT IN (0,4,11) THEN
      CALL godogs_m3_bag_state(who,bag_items,bag_qty,bag_mass,bag_slots_used);
      IF carried>0 THEN
        CALL godogs_m3_contents(who,carried,0,hand_items,hand_qty,hand_mass,dummy);
        SET hand_mass=hand_mass+crate_mass;
      END IF;
      IF vehicle_write THEN
        SELECT COUNT(*),COALESCE(SUM(mass),0) INTO truck_count,truck_mass
          FROM godogs_m3_payload WHERE cargo_id=store_id;
      END IF;
      IF op=10 AND (who=car_owner OR (NOT car_locked AND car_space=target)) THEN
        SELECT JSON_ARRAY(COALESCE(SUM(IF(s.kind=0,s.units,0)),0),COALESCE(SUM(IF(s.kind=1,s.units,0)),0),
                          COALESCE(SUM(IF(s.kind=2,s.units,0)),0),COALESCE(SUM(IF(s.kind=3,s.units,0)),0))
          INTO truck_items FROM godogs_m3_box b JOIN godogs_m3_stock s
            ON s.owner_id=b.owner_id AND s.box_id=b.box_id
          WHERE b.cargo_id=store_id AND b.in_use AND s.units>0;
      END IF;
    END IF;
    SELECT JSON_ARRAY(MAX(IF(kind=0,mass,0)),MAX(IF(kind=1,mass,0)),
                      MAX(IF(kind=2,mass,0)),MAX(IF(kind=3,mass,0))),
           JSON_ARRAY(MAX(IF(kind=0,stack_size,0)),MAX(IF(kind=1,stack_size,0)),
                      MAX(IF(kind=2,stack_size,0)),MAX(IF(kind=3,stack_size,0)))
      INTO weights,stacks_list FROM godogs_m3_material;
    IF full_read THEN
      SELECT price_version,since_ms,unit_price,JSON_ARRAY(unit_price,silver_price,gold_price,gem_price)
        INTO price_id,price_ms,buyback,price_list
        FROM godogs_m3_price WHERE price_version=JSON_EXTRACT(seed,'$.price_version');
    ELSE
      SET instant=CAST(UNIX_TIMESTAMP(SYSDATE(3))*1000 AS UNSIGNED);
      SELECT price_version,since_ms,unit_price,JSON_ARRAY(unit_price,silver_price,gold_price,gem_price)
        INTO price_id,price_ms,buyback,price_list
        FROM godogs_m3_price WHERE since_ms<=instant ORDER BY since_ms DESC LIMIT 1 FOR SHARE;
      IF deposit_qty=0 AND refill>0 AND refill<=instant THEN
        -- 其他人可能已补充并采走部分矿石。只为实际到期的矿点持锁复核。
        IF op<>4 THEN
          SELECT remaining,refill_ms INTO deposit_qty,refill
            FROM godogs_m3_mine WHERE space_id=target FOR UPDATE;
        END IF;
        IF deposit_qty=0 AND refill>0 AND refill<=instant THEN
          SET deposit_qty=deposit_limit,refill=0;
          UPDATE godogs_m3_mine SET remaining=deposit_qty,refill_ms=0 WHERE space_id=target;
        END IF;
      END IF;
    END IF;

    request_step: BEGIN
      IF op=0 THEN
        IF NOT full_read THEN
          CALL godogs_hunt(who,target,rid,op,instant,scene_in,locked_versions,combat,why);
        END IF;
        SET accepted=TRUE;
        SELECT request_id INTO ticket FROM godogs_m3_order
          WHERE character_id=who AND applied AND action_id IN (9,10)
          ORDER BY seq DESC LIMIT 1;
        LEAVE request_step;
      END IF;
      IF rid=0 THEN SET why='缺少原请求号'; LEAVE request_step; END IF;
      SELECT TRUE,action_id=op AND requested_qty=qty AND preview_version=quoted
        AND requested_tool=tool_in AND requested_slot=slot_in AND requested_items=requested
        AND market_request=market_intent
        INTO old_request,accepted FROM godogs_m3_order
        WHERE character_id=who AND request_id=rid;
      IF old_request THEN
        IF op=11 OR accepted THEN
          SET ticket=rid;
          SELECT applied,reason INTO accepted,why FROM godogs_m3_order
            WHERE character_id=who AND request_id=rid;
        ELSE
          SET why='原请求内容有变化，请查询原单';
        END IF;
        LEAVE request_step;
      END IF;
      -- 第二段能证明动作已经发生，不能证明第一段的命中。根号不得复用。
      IF EXISTS(SELECT 1 FROM godogs_combat_member
          WHERE category=1 AND source_id=who AND root_id=rid) THEN
        SET why=CONCAT('上挑证据不足，下压已记录，请查询下压原单 ',rid ^ 1);
        LEAVE request_step;
      END IF;
      IF op=11 THEN SET why='尚未查到原单，请稍后重查'; LEAVE request_step; END IF;
      -- 旧版本只可查询已存在的请求。缺少现场依据的命令不能启动第二套业务判定。
      IF NOT scene_owned OR (op IN (35,36,48) AND decision_ms=0) THEN
        SET why='缺少现场操作记录，请重新连接'; LEAVE request_step;
      END IF;
      IF op BETWEEN 37 AND 39 AND scene_valid=1 THEN
        SET why='尚未查到现场护送记录，请稍后重查'; LEAVE request_step;
      END IF;
      IF op NOT IN (1,2,3,4,5,6,7,8,9,10,13,14,15,16,17,18,19,21,22,23,24,25,26,27,28,
                    32,33,34,35,36,37,38,39,46,47,48) THEN
        SET why='无效的作业类型'; LEAVE request_step;
      END IF;
      IF EXISTS(SELECT 1 FROM phase6_player.asset_operation
        WHERE character_id=who AND request_id=rid) THEN
        SET why='请求号已用于其他资产操作'; LEAVE request_step;
      END IF;
      SET business=REPLACE(UUID(),'-',''),ticket=rid;
      -- 位置、报价或余量变化导致拒绝时，资产回执也要记买方已有的同类物品。
      -- 非法品类用混合矿物标识，不能映射为相邻的有效商品。
      IF op=24 THEN SET item_code=IF(mat_in BETWEEN 0 AND 3,3103+mat_in,3100); END IF;

      apply_step: BEGIN
        IF expected_life<>current_life OR (health=0 AND op<>32) OR (health>0 AND op=32) THEN
          SET why=IF(health=0,'本次生命已结束，请先回主城复活','生命状态已变化，请重新操作');
          LEAVE apply_step;
        END IF;
        IF scene_valid<>1 OR scene_valid IS NULL THEN
          SET why=COALESCE(NULLIF(LEFT(scene_reason,96),''),'位置或现场状态有变化，请靠近目标并停稳');
          LEAVE apply_step;
        END IF;
        IF op IN (3,13,14) AND car_owner<>who THEN
          SET why='仅车主可以办理此项操作'; LEAVE apply_step;
        END IF;
        IF op IN (7,8,10,13,14) AND (car_owner=0 OR car_space<>target) THEN
          SET why='车辆尚未提出或不在当前现场'; LEAVE apply_step;
        END IF;
        IF op IN (7,8,10) AND car_locked AND car_owner<>who THEN
          SET why='车仓已上锁，仅车主可装卸或交付'; LEAVE apply_step;
        END IF;
        IF op IN (8,10) AND observed_version<>car_version THEN
          SET why='车仓已变化，请重新确认货物'; LEAVE apply_step;
        END IF;

        -- 领奖、购买、维修及操作都只认当前角色名下的未报废实例。
        IF op IN (1,15) THEN
          IF op=15 AND qty NOT BETWEEN 2 AND 12 THEN SET why='请选择商店中的装备'; LEAVE apply_step; END IF;
          IF op=1 AND has_claim THEN SET why='已领取过福利镐'; LEAVE apply_step; END IF;
          SET gear_kind=IF(op=1,1,qty);
          SELECT cost,base_hp,weight_half,asset_id INTO gear_cost,gear_max,gear_mass,gear_asset
            FROM godogs_m3_spec WHERE kind=gear_kind FOR SHARE;
          IF bag_mass+gear_mass>bag_limit*2 OR bag_slots_used>=slot_limit THEN
            SET why='背包格位或剩余载重不足'; LEAVE apply_step;
          END IF;
          IF funds<gear_cost THEN SET why='购买装备余额不足'; LEAVE apply_step; END IF;
        ELSEIF op IN (4,16,17,18,19) AND NOT (op=18 AND slot_in=0 AND tool_in=0) THEN
          SELECT t.tool_id,t.kind,COALESCE(t.slot_no,0),t.durability,t.max_durability,t.repairs,
                 p.repair_limit,p.hp_loss,p.fee,p.yield_count,p.silver_bp,p.gold_bp,p.gem_bp,p.asset_id
            INTO gear_id,gear_kind,gear_slot,gear_hp,gear_max,gear_repairs,
                 gear_limit,gear_loss,gear_fee,gear_yield,gear_silver,gear_gold,gear_gem,gear_asset
            FROM godogs_m3_tool t JOIN godogs_m3_catalog p ON p.space_id=target AND p.kind=t.kind
            WHERE t.tool_id=tool_in AND t.owner_id=who AND NOT t.retired AND t.relic_id IS NULL FOR UPDATE;
          IF gear_id=0 THEN SET why='请选择本人持有的装备'; LEAVE apply_step; END IF;
          IF op IN (4,19) AND gear_kind>3 THEN
            SET why='当前装备已变化或不支持该动作'; LEAVE apply_step;
          END IF;
          -- 装备、拿出、开采均查同一份规则。停用后仍允许原持有人卸下与收起。
          IF op IN (4,16,18) THEN
            SELECT d.is_open AND (op=16 OR d.can_draw) INTO slot_allowed
              FROM godogs_m3_slot_rule r JOIN godogs_m3_slot d ON d.slot_no=r.slot_no
              WHERE r.kind=gear_kind AND r.slot_no=IF(op=4,gear_slot,slot_in) FOR SHARE;
            IF NOT slot_allowed THEN SET why='此装备位未开放或不接受该物品'; LEAVE apply_step; END IF;
          END IF;
          -- 可维修和最后一镐报废都要求角色总账仍持有该类实物。实例归属已在上方锁定。
          IF op IN (4,19) THEN
            SELECT quantity>0 INTO asset_owned FROM phase6_player.asset_balance
              WHERE character_id=who AND asset_kind='ITEM' AND asset_id=gear_asset FOR UPDATE;
            IF NOT asset_owned THEN SET why='装备归属已变化，请重新查看背包'; LEAVE apply_step; END IF;
          END IF;
        END IF;

        -- 核准每类数量后才有扣物资格。混装与整单交付不自动缩减玩家选量。
        IF op IN (5,9,10) THEN
          IF qty<=0 OR JSON_TYPE(requested)<>'ARRAY' OR JSON_LENGTH(requested)<>4 THEN
            SET why='请重新选择四类矿石的数量'; LEAVE apply_step;
          END IF;
          IF op=5 AND carried>0 THEN SET why='请先装车或将手中的箱子拆回'; LEAVE apply_step; END IF;
          IF op IN (9,10) AND price_id=0 THEN SET why='当前无有效收购价'; LEAVE apply_step; END IF;
          IF held_sale AND (carried<>tool_in OR hand_qty<>qty) THEN
            SET why='手中箱号或货物数量已变化，请重新确认整箱交付'; LEAVE apply_step;
          END IF;
          SET source_items=IF(op=10,truck_items,IF(held_sale,hand_items,bag_items)),i=0;
          WHILE i<4 DO
            IF JSON_TYPE(JSON_EXTRACT(requested,CONCAT('$[',i,']')))<>'INTEGER' THEN
              SET why='请选择整件数量'; LEAVE apply_step;
            END IF;
            SET units_i=CAST(JSON_EXTRACT(requested,CONCAT('$[',i,']')) AS SIGNED);
            IF units_i<0 OR units_i>CAST(JSON_EXTRACT(source_items,CONCAT('$[',i,']')) AS SIGNED) THEN
              SET why='所选来源的矿石不足，请重新选量'; LEAVE apply_step;
            END IF;
            IF units_i>0 THEN
              SET kind_count=kind_count+1,only_kind=i,parts_count=parts_count+units_i,
                  cost_i=CAST(JSON_EXTRACT(price_list,CONCAT('$[',i,']')) AS SIGNED),
                  weight_i=CAST(JSON_EXTRACT(weights,CONCAT('$[',i,']')) AS SIGNED),
                  total_due=total_due+cost_i*units_i,parts_mass=parts_mass+weight_i*units_i;
            END IF;
            SET i=i+1;
          END WHILE;
          IF parts_count<>qty THEN SET why='件数合计有变化，请重新选量'; LEAVE apply_step; END IF;
          IF op=5 AND parts_mass+crate_mass>crate_limit THEN
            SET why='箱重超过上限，请减少装箱数量'; LEAVE apply_step;
          END IF;
          IF op IN (9,10) THEN CALL godogs_m5_hold(who,reserved_cash); END IF;
          IF op IN (9,10) AND total_due+funds+reserved_cash>2147483647 THEN
            SET why='交货后余额超出限额'; LEAVE apply_step;
          END IF;
        ELSEIF op=8 THEN
          IF carried>0 THEN SET why='请先腾出双手'; LEAVE apply_step; END IF;
          SELECT box_id,owner_id INTO used_box,goods_owner FROM godogs_m3_box
            WHERE cargo_id=store_id AND in_use
            ORDER BY loaded_version DESC,box_id DESC LIMIT 1 FOR UPDATE;
          IF used_box=0 THEN SET why='车仓里没有可取的箱子'; LEAVE apply_step; END IF;
          CALL godogs_m3_contents(goods_owner,used_box,0,source_items,parts_count,dummy,unused_slots);
          IF parts_count=0 THEN SET why='箱内没有可取的货物'; LEAVE apply_step; END IF;
        END IF;

        -- 跨人卸货只从这一箱的原货主转移，自己取回时不产生资产分录。
        IF op=8 AND goods_owner<>who THEN
          SET goods_ver=CAST(JSON_EXTRACT(locked_versions,CONCAT('$."',goods_owner,'"')) AS UNSIGNED);
          IF goods_ver IS NULL THEN SET why='货物归属正在变化，请稍后再取'; LEAVE apply_step; END IF;
          SET i=0;
          WHILE i<4 DO
            SET units_i=CAST(JSON_EXTRACT(source_items,CONCAT('$[',i,']')) AS SIGNED);
            IF units_i>0 THEN
              SET asset_owned=FALSE;
              SELECT quantity>=units_i INTO asset_owned FROM phase6_player.asset_balance
                WHERE character_id=goods_owner AND asset_kind='ITEM' AND asset_id=3103+i FOR UPDATE;
              IF NOT asset_owned THEN
                SET why='车仓实物余额不足，未扣减货物'; LEAVE apply_step;
              END IF;
            END IF;
            SET i=i+1;
          END WHILE;
        END IF;

        IF op=10 THEN
          -- 每种矿石按最近装入的箱子优先。对本箱只扣所选数量减去前面各箱所含的余数。
          -- 车仓行已独占，首个一致读在取锁之后。计划保留箱号和货主，写入前核实整单。
          SELECT JSON_ARRAYAGG(JSON_OBJECT('actor',a.actor,'box',a.box_key,'mat',a.mat,
                                          'n',LEAST(a.stock,a.needed)))
            INTO allocations FROM (
              SELECT b.owner_id AS actor,b.box_id AS box_key,s.kind AS mat,s.units AS stock,
                CAST(JSON_EXTRACT(requested,CONCAT('$[',s.kind,']')) AS SIGNED)
                  -COALESCE(SUM(s.units) OVER (PARTITION BY s.kind
                    ORDER BY b.loaded_version DESC,b.box_id DESC
                    ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING),0) AS needed
              FROM godogs_m3_box b JOIN godogs_m3_stock s
                ON s.owner_id=b.owner_id AND s.box_id=b.box_id
              WHERE b.cargo_id=store_id AND b.in_use AND s.units>0
            ) a WHERE a.needed>0;
          -- 同人同类合并，同一货主的所有扣减共用一个版本。卖家也可能是其中一位货主。
          SELECT COUNT(DISTINCT d.actor),COUNT(DISTINCT IF(d.actor<>who,d.actor,NULL)),
                 COALESCE(SUM(d.n),0),JSON_ARRAYAGG(JSON_OBJECT(
                   'actor',d.actor,'mat',d.mat,'n',d.n,'idx',d.idx,
                   'ver',CAST(JSON_EXTRACT(locked_versions,CONCAT('$."',d.actor,'"')) AS UNSIGNED)))
            INTO owner_count,other_owners,allocated,debits FROM (
              SELECT x.actor,x.mat,SUM(x.n) AS n,DENSE_RANK() OVER (ORDER BY x.actor) AS idx
              FROM JSON_TABLE(allocations,'$[*]' COLUMNS(
                actor BIGINT UNSIGNED PATH '$.actor',mat INT PATH '$.mat',n INT PATH '$.n')) x
              GROUP BY x.actor,x.mat
            ) d;
          IF allocated<>qty OR owner_count NOT BETWEEN 1 AND 9999 THEN
            SET why='车仓数量已变化，请重新确认'; LEAVE apply_step;
          END IF;
          IF EXISTS(SELECT 1 FROM JSON_TABLE(debits,'$[*]' COLUMNS(
              actor BIGINT UNSIGNED PATH '$.actor',mat INT PATH '$.mat',n INT PATH '$.n',
              prior_ver BIGINT UNSIGNED PATH '$.ver')) d
              LEFT JOIN phase6_player.asset_balance a ON a.character_id=d.actor
                AND a.asset_kind='ITEM' AND a.asset_id=3103+d.mat
              WHERE d.prior_ver IS NULL OR a.quantity IS NULL OR a.quantity<d.n FOR UPDATE OF a) THEN
            SET why='货主归属或实物余额已变化，未扣减货物'; LEAVE apply_step;
          END IF;
          -- 总账主键不含角色号。多货主共用 23 位 UUID 前缀 + M + 4 位人数；
          -- 主号尾 0000 只收款。各货主按角色号升序取 0001 至人数，均无额外角色请求。
          IF owner_count>1 THEN SET business=CONCAT(LEFT(business,23),'M',LPAD(owner_count,4,'0'),'0000'); END IF;
        END IF;

        IF op IN (1,15) THEN
          SET actual=1,paid=gear_cost,rate=gear_cost,funds=funds-paid;
          INSERT INTO godogs_m3_tool(owner_id,kind,durability,max_durability)
            VALUES(who,gear_kind,gear_max,gear_max);
          SET gear_id=LAST_INSERT_ID(),item_code=gear_asset;
          IF op=1 THEN SET has_claim=TRUE; END IF;
          IF paid>0 THEN CALL godogs_m3_post(who,business,ver+1,'BUY','CURRENCY',1,-paid); END IF;
          CALL godogs_m3_post(who,business,ver+1,'BUY','ITEM',item_code,1);
        ELSEIF op=2 THEN
          IF car_owner>0 THEN
            SET why=IF(car_owner=who,'已经购车，请查看提车状态','本车已售出，未扣款');
            LEAVE apply_step;
          END IF;
          IF funds<truck_cost THEN SET why='购车余额不足'; LEAVE apply_step; END IF;
          SET item_code=3102,car_owner=who,actual=1,paid=truck_cost,rate=truck_cost,funds=funds-paid;
          CALL godogs_m3_post(who,business,ver+1,'BUY','CURRENCY',1,-paid);
          CALL godogs_m3_post(who,business,ver+1,'BUY','ITEM',3102,1);
        ELSEIF op=3 THEN
          IF car_space>0 THEN SET why='车辆已提出，请前往车辆所在现场'; LEAVE apply_step; END IF;
          SET car_space=target,actual=1;
        ELSEIF op=4 THEN
          IF carried>0 OR grip=0 OR gear_slot<>grip OR gear_hp<1 OR qty<>1 THEN
            SET why='请拿出有耐久的矿镐，每次完成一镐'; LEAVE apply_step;
          END IF;
          IF deposit_qty=0 THEN SET why='矿面已经采尽，请等待恢复'; LEAVE apply_step; END IF;
          SET units_i=LEAST(gear_yield,deposit_qty);
          SET limit_items=JSON_ARRAY(units_i,IF(gear_silver>0,1,0),IF(gear_gold>0,1,0),IF(gear_gem>0,1,0));
          CALL godogs_m3_fits(who,limit_items,bag_limit*2,slot_limit,can_fit);
          IF NOT can_fit THEN
            SET why='请为铜矿和三种额外矿物预留格位与重量，未扣除耐久'; LEAVE apply_step;
          END IF;
          -- 三个独立随机事件。原号命中旧订单时不会进入此分支。
          SET items_out=JSON_ARRAY(units_i,IF(RAND()*10000<gear_silver,1,0),
            IF(RAND()*10000<gear_gold,1,0),IF(RAND()*10000<gear_gem,1,0));
          SET deposit_qty=deposit_qty-units_i;
          IF deposit_qty=0 THEN SET refill=instant+recharge*1000; END IF;
          UPDATE godogs_m3_mine SET remaining=deposit_qty,refill_ms=refill WHERE space_id=target;
          SET i=0;
          WHILE i<4 DO
            SET units_i=CAST(JSON_EXTRACT(items_out,CONCAT('$[',i,']')) AS SIGNED);
            IF units_i>0 THEN
              SET actual=actual+units_i;
              INSERT INTO godogs_m3_stock VALUES(who,0,i,units_i)
                ON DUPLICATE KEY UPDATE units=units+units_i;
              CALL godogs_m3_post(who,business,ver+1,'REWARD','ITEM',3103+i,units_i);
            END IF;
            SET i=i+1;
          END WHILE;
          IF gear_hp=1 AND gear_repairs>=gear_limit THEN
            UPDATE godogs_m3_tool SET durability=0,slot_no=NULL,retired=TRUE
              WHERE tool_id=gear_id AND owner_id=who AND NOT retired AND durability=1;
            IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 retirement state changed'; END IF;
            SET grip=0,item_code=gear_asset;
            CALL godogs_m3_post(who,business,ver+1,'USE','ITEM',item_code,-1);
          ELSE
            UPDATE godogs_m3_tool SET durability=durability-1 WHERE tool_id=gear_id;
            IF gear_hp=1 THEN SET grip=0; END IF;
          END IF;
        ELSEIF op=5 THEN
          CALL godogs_m4_crate(who,NULL,0,box_key);
          SET grip=0,used_box=box_key,actual=qty,items_out=requested,i=0;
          WHILE i<4 DO
            SET units_i=CAST(JSON_EXTRACT(requested,CONCAT('$[',i,']')) AS SIGNED);
            IF units_i>0 THEN CALL godogs_m3_move(who,0,box_key,i,units_i); END IF;
            SET i=i+1;
          END WHILE;
        ELSEIF op=6 THEN
          IF carried=0 THEN SET why='手中没有可拆的箱子'; LEAVE apply_step; END IF;
          CALL godogs_m3_fits(who,hand_items,bag_limit*2,slot_limit,can_fit);
          IF NOT can_fit THEN SET why='背包装不下整箱，请先腾出空间'; LEAVE apply_step; END IF;
          SET used_box=carried,actual=hand_qty,items_out=hand_items,i=0;
          WHILE i<4 DO
            SET units_i=CAST(JSON_EXTRACT(hand_items,CONCAT('$[',i,']')) AS SIGNED);
            IF units_i>0 THEN CALL godogs_m3_move(who,carried,0,i,units_i); END IF;
            SET i=i+1;
          END WHILE;
          UPDATE godogs_m3_box SET in_use=FALSE WHERE box_id=carried;
        ELSEIF op=7 THEN
          IF carried=0 OR hand_qty=0 THEN SET why='请先从背包装箱'; LEAVE apply_step; END IF;
          IF hand_mass>crate_limit THEN SET why='箱重超过上限，请重新装箱'; LEAVE apply_step; END IF;
          IF truck_count>=truck_slots THEN SET why='车仓格位已满'; LEAVE apply_step; END IF;
          IF truck_mass+hand_mass>truck_limit*2 THEN SET why='车辆剩余载重不足'; LEAVE apply_step; END IF;
          SET used_box=carried,actual=hand_qty,items_out=hand_items;
          -- 装车只改变位置及装载顺序。货主仍是装货者，装车时不转移角色总账。
          UPDATE godogs_m3_box SET cargo_id=store_id,loaded_version=car_version+1
            WHERE box_id=carried AND held_by=who AND cargo_id IS NULL AND in_use;
          IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 held box changed'; END IF;
        ELSEIF op=8 THEN
          IF who<>goods_owner THEN
            -- 按同一业务号作对称分录，矿物随原箱归取货人。
            SET i=0;
            WHILE i<4 DO
              SET units_i=CAST(JSON_EXTRACT(source_items,CONCAT('$[',i,']')) AS SIGNED);
              IF units_i>0 THEN
                CALL godogs_m3_post(goods_owner,business,goods_ver+1,'USE','ITEM',3103+i,-units_i);
                CALL godogs_m3_post(who,business,ver+1,'REWARD','ITEM',3103+i,units_i);
              END IF;
              SET i=i+1;
            END WHILE;
            -- 连空堆叠一起变更归属，箱号不变，原货主不再保留任何一份箱内物品。
            UPDATE godogs_m3_stock SET owner_id=who WHERE owner_id=goods_owner AND box_id=used_box;
            IF ROW_COUNT()=0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 box stock changed'; END IF;
            UPDATE phase6_player.player_owner_guard SET asset_version=goods_ver+1
              WHERE character_id=goods_owner AND asset_version=goods_ver;
            IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 cargo owner changed'; END IF;
          END IF;
          UPDATE godogs_m3_box SET owner_id=who,cargo_id=NULL,loaded_version=0
            WHERE box_id=used_box AND owner_id=goods_owner AND cargo_id=store_id AND in_use;
          IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 cargo changed'; END IF;
          SET grip=0,items_out=source_items,actual=parts_count;
        ELSEIF op IN (9,10) THEN
          SET actual=qty,paid=total_due,funds=funds+paid,items_out=requested,prices_out=price_list,
              item_code=IF(kind_count=1,3103+only_kind,3100),i=0;
          IF kind_count=1 THEN SET rate=CAST(JSON_EXTRACT(price_list,CONCAT('$[',only_kind,']')) AS SIGNED); END IF;
          WHILE op=9 AND i<4 DO
            SET units_i=CAST(JSON_EXTRACT(requested,CONCAT('$[',i,']')) AS SIGNED);
            IF units_i>0 THEN
              IF held_sale THEN
                -- 整箱各类必须匹配，不能用背包补足或误售后拿起的另一箱。
                UPDATE godogs_m3_stock SET units=0
                  WHERE owner_id=who AND box_id=carried AND kind=i AND units=units_i;
                IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 held contents changed'; END IF;
              ELSE
                CALL godogs_m3_consume(who,0,i,units_i);
              END IF;
              CALL godogs_m3_post(who,business,ver+1,'USE','ITEM',3103+i,-units_i);
            END IF;
            SET i=i+1;
          END WHILE;
          IF held_sale THEN
            SET used_box=carried;
            UPDATE godogs_m3_box SET in_use=FALSE WHERE held_by=who AND box_id=carried;
            IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 held box changed'; END IF;
          ELSEIF op=10 THEN
            UPDATE godogs_m3_stock s JOIN JSON_TABLE(allocations,'$[*]' COLUMNS(
                actor BIGINT UNSIGNED PATH '$.actor',box_key BIGINT UNSIGNED PATH '$.box',
                mat INT PATH '$.mat',n INT PATH '$.n')) d
              ON s.owner_id=d.actor AND s.box_id=d.box_key AND s.kind=d.mat
              SET s.units=s.units-d.n WHERE s.units>=d.n;
            IF ROW_COUNT()<>JSON_LENGTH(allocations) THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 allocation changed'; END IF;
            WHILE i<JSON_LENGTH(debits) DO
              SELECT d.actor,d.mat,d.n,d.prior_ver,d.idx
                INTO goods_owner,only_kind,units_i,goods_ver,debit_index
                FROM JSON_TABLE(JSON_EXTRACT(debits,CONCAT('$[',i,']')),'$' COLUMNS(
                   actor BIGINT UNSIGNED PATH '$.actor',mat INT PATH '$.mat',n INT PATH '$.n',
                   prior_ver BIGINT UNSIGNED PATH '$.ver',idx INT PATH '$.idx')) d;
              SET debit_id=IF(owner_count=1,business,CONCAT(LEFT(business,28),LPAD(debit_index,4,'0')));
              CALL godogs_m3_post(goods_owner,debit_id,goods_ver+1,'USE','ITEM',3103+only_kind,-units_i);
              SET i=i+1;
            END WHILE;
            -- 同一行只更新一次。卖家的全部分录和货款在下方共用 ver+1，避免重复推进。
            UPDATE phase6_player.player_owner_guard g JOIN JSON_TABLE(debits,'$[*]' COLUMNS(
                actor BIGINT UNSIGNED PATH '$.actor',prior_ver BIGINT UNSIGNED PATH '$.ver')) d
              ON g.character_id=d.actor AND g.asset_version=d.prior_ver
              SET g.asset_version=g.asset_version+1 WHERE g.character_id<>who;
            IF ROW_COUNT()<>other_owners THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M3.1 cargo owners changed'; END IF;
            UPDATE godogs_m3_box b SET cargo_id=NULL,loaded_version=0,in_use=FALSE
              WHERE b.cargo_id=store_id AND NOT EXISTS
                (SELECT 1 FROM godogs_m3_stock s WHERE s.owner_id=b.owner_id AND s.box_id=b.box_id AND s.units>0);
          END IF;
          CALL godogs_m3_post(who,business,ver+1,'REWARD','CURRENCY',1,paid);
        ELSEIF op IN (13,14) THEN
          SET car_locked=(op=13);
        ELSEIF op=16 THEN
          IF carried>0 THEN SET why='请空出双手后选择装备位'; LEAVE apply_step; END IF;
          IF gear_slot=slot_in THEN SET why='装备已在此位置'; LEAVE apply_step; END IF;
          SELECT COUNT(*) INTO other_tool FROM godogs_m3_tool WHERE owner_id=who AND slot_no=slot_in;
          IF gear_slot>0 AND other_tool>0 AND bag_slots_used>=slot_limit THEN
            SET why='背包没有空格收回被替换的装备'; LEAVE apply_step;
          END IF;
          UPDATE godogs_m3_tool SET slot_no=NULL WHERE owner_id=who AND slot_no=slot_in;
          UPDATE godogs_m3_tool SET slot_no=slot_in WHERE tool_id=gear_id;
          IF grip=slot_in OR grip=gear_slot THEN SET grip=0; END IF;
          SET actual=1;
        ELSEIF op=17 THEN
          IF gear_slot=0 OR gear_slot<>slot_in THEN SET why='装备位已变化'; LEAVE apply_step; END IF;
          IF bag_slots_used>=slot_limit THEN SET why='背包没有空格'; LEAVE apply_step; END IF;
          UPDATE godogs_m3_tool SET slot_no=NULL WHERE tool_id=gear_id;
          IF grip=slot_in THEN SET grip=0; END IF;
          SET actual=1;
        ELSEIF op=18 THEN
          IF slot_in=0 AND tool_in=0 THEN SET grip=0;
          ELSEIF carried>0 OR slot_in<>gear_slot OR gear_hp<=0 THEN
            SET why='请空出双手，选择已穿戴的可用装备'; LEAVE apply_step;
          ELSE SET grip=slot_in;
          END IF;
          SET actual=1;
        ELSEIF op=19 THEN
          IF gear_hp>0 OR gear_repairs>=gear_limit OR gear_max<=gear_loss THEN
            SET why='仅耐久耗尽且仍有维修次数的矿镐可修'; LEAVE apply_step;
          END IF;
          IF funds<gear_fee THEN SET why='维修余额不足'; LEAVE apply_step; END IF;
          UPDATE godogs_m3_tool SET max_durability=gear_max-gear_loss,
            durability=gear_max-gear_loss,repairs=repairs+1
            WHERE tool_id=gear_id AND owner_id=who AND NOT retired AND durability=0 AND repairs=gear_repairs;
          IF ROW_COUNT()<>1 THEN SET why='矿镐状态已变化，未收取维修费'; LEAVE apply_step; END IF;
          SET actual=1,rate=gear_fee,paid=gear_fee,funds=funds-paid,item_code=3120+gear_kind;
          CALL godogs_m3_post(who,business,ver+1,'BUY','CURRENCY',1,-paid);
        ELSEIF op BETWEEN 21 AND 28 THEN
          market_step: BEGIN
            DECLARE current_ver,visit_id,marker_id BIGINT UNSIGNED DEFAULT 0;
            DECLARE listing_qty,listing_price,stock_qty,close_code INT DEFAULT 0;
            DECLARE seller_funds BIGINT UNSIGNED DEFAULT 0;
            DECLARE is_open BOOLEAN DEFAULT FALSE;
            IF site_in<=0 OR source_box=0 OR mat_in NOT BETWEEN 0 AND 3 THEN
              SET why='请选择有效的营业点、箱号和品类'; LEAVE apply_step;
            END IF;

            IF op=21 THEN
              -- 只移动手中真实周转箱。占位在获得车仓和场地写权之后再次读取。
              IF carried<>source_box OR hand_qty<=0 OR hand_mass>crate_limit THEN
                SET why='请先从背包装好一箱矿石，再选择放置点'; LEAVE apply_step;
              END IF;
              IF EXISTS(SELECT 1 FROM godogs_m3_box
                  WHERE ground_space=target AND ground_site=site_in FOR UPDATE) THEN
                SET why='该位置已有营业箱，请另选空位'; LEAVE apply_step;
              END IF;
              -- 真实位置在本事务写入原单后一起变更，原单流水号即本次放置身份。
              SET seller=who,used_box=source_box,actual=hand_qty,items_out=hand_items;
              LEAVE market_step;
            END IF;

            -- 只处理原次放置。开锁允许进行中有人先买走部分库存，不能沿用到重新放置的箱子。
            SELECT owner_id,stock_version,placed_version,marker_version,opened,last_close
              INTO seller,current_ver,visit_id,marker_id,is_open,close_code
              FROM godogs_m3_box
              WHERE box_id=source_box AND ground_space=target AND ground_site=site_in FOR UPDATE;
            IF seller=0 OR visit_id<>placement_in THEN
              SET why='原营业箱已收回或移动，请重新选择'; LEAVE apply_step;
            END IF;
            IF op IN (22,23,27,28) AND seller<>who THEN
              SET why='仅箱主可以管理这个营业箱'; LEAVE apply_step;
            END IF;
            IF op IN (24,25) AND seller=who THEN
              SET why='不能购买自己的挂牌或撬开自己的箱锁'; LEAVE apply_step;
            END IF;
            IF is_open AND op IN (22,23,24,25,28) THEN
              SET why='锁已打开，挂牌已结束'; LEAVE apply_step;
            END IF;
            IF op=26 AND NOT is_open THEN
              SET why='锁尚未打开，无法取物'; LEAVE apply_step;
            END IF;
            SELECT available,unit_price INTO listing_qty,listing_price
              FROM godogs_m4_offer WHERE box_id=source_box AND kind=mat_in FOR UPDATE;
            IF op IN (23,24) AND listing_qty=0 THEN
              SET why='这条货单已售罄或撤下'; LEAVE apply_step;
            END IF;
            IF op=24 AND listing_price<>ask_in THEN
              SET why='单价已变化，请重新确认'; LEAVE apply_step;
            END IF;
            IF op<>25 AND current_ver<>source_version THEN
              SET why='货单或库存已变化，请按当前余量重新确认'; LEAVE apply_step;
            END IF;
            IF op IN (22,24,26,28) AND qty<=0 THEN
              SET why='请选择正整数件数'; LEAVE apply_step;
            END IF;
            CALL godogs_m3_contents(seller,source_box,0,source_items,parts_count,parts_mass,dummy);
            SET stock_qty=CAST(JSON_EXTRACT(source_items,CONCAT('$[',mat_in,']')) AS SIGNED),
                weight_i=CAST(JSON_EXTRACT(weights,CONCAT('$[',mat_in,']')) AS SIGNED);
            IF op IN (22,24,26) AND qty>stock_qty THEN
              SET why='箱内该品类余量不足，请重新选量'; LEAVE apply_step;
            END IF;
            IF op=22 THEN
              IF ask_in<=0 THEN SET why='请填写正整数单价'; LEAVE apply_step; END IF;
              -- 报价是当前该品类希望挂牌的总件数。更新同一行，不能叠挂同一实物。
              INSERT INTO godogs_m4_offer VALUES(source_box,mat_in,qty,ask_in,current_ver+1,instant)
                ON DUPLICATE KEY UPDATE available=qty,unit_price=ask_in,
                  line_version=current_ver+1,changed_ms=instant;
              SET start_listing=(marker_id=0);
              SET actual=qty,rate=ask_in,close_code=0;
            ELSEIF op=23 THEN
              DELETE FROM godogs_m4_offer WHERE box_id=source_box AND kind=mat_in;
              SET actual=listing_qty,rate=listing_price,close_code=1;
            ELSEIF op=25 THEN
              -- 这里只结束挂牌、开启访问。取物必须另发明确数量的请求。
              IF parts_count=0 THEN SET why='箱内已无货物'; LEAVE apply_step; END IF;
              DELETE FROM godogs_m4_offer WHERE box_id=source_box;
              SET is_open=TRUE,marker_id=0;
            ELSEIF op=27 THEN
              IF is_open AND parts_count>0 THEN
                SET why='箱锁已打开，请先按件取完余货'; LEAVE apply_step;
              END IF;
              -- op27 的 price_version 必须是箱主确认收回时看到的整轮挂牌号。
              -- 在售行、位置和原单同一事务提交，不能把货单带走或误撤另一轮挂牌。
              IF NOT (quoted <=> marker_id) THEN
                SET why='挂牌已变化，请重新确认收回整箱及撤下全部货单'; LEAVE apply_step;
              END IF;
              IF parts_count>0 AND carried>0 THEN SET why='请先腾出双手'; LEAVE apply_step; END IF;
              DELETE FROM godogs_m4_offer WHERE box_id=source_box;
              IF (ROW_COUNT()>0)<>(marker_id>0) THEN
                SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M4 inconsistent recovery marker';
              END IF;
              UPDATE godogs_m3_box SET ground_space=NULL,ground_site=NULL,in_use=parts_count>0,
                opened=FALSE,marker_version=0,stock_version=current_ver+1,updated_ms=instant,last_close=0
                WHERE box_id=source_box AND owner_id=who AND ground_space=target AND ground_site=site_in
                  AND placed_version=placement_in AND stock_version=source_version AND marker_version=quoted;
              IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M4 recovery changed'; END IF;
              IF parts_count>0 THEN SET grip=0; END IF;
              SET actual=parts_count,items_out=source_items,used_box=source_box;
              LEAVE market_step;
            ELSEIF op=28 THEN
              IF qty>CAST(JSON_EXTRACT(bag_items,CONCAT('$[',mat_in,']')) AS SIGNED) THEN
                SET why='本人背包内该品类不足'; LEAVE apply_step;
              END IF;
              IF parts_mass+qty*weight_i+crate_mass>crate_limit THEN
                SET why='补货后将超过箱重上限'; LEAVE apply_step;
              END IF;
              CALL godogs_m3_move(who,0,source_box,mat_in,qty);
              SET actual=qty,close_code=0;
            ELSEIF op IN (24,26) THEN
              SET limit_items=JSON_SET(blank,CONCAT('$[',mat_in,']'),qty);
              IF op=24 THEN
                IF listing_qty<qty THEN SET why='可售量不足，请重新选量'; LEAVE apply_step; END IF;
                IF car_owner=0 OR car_space<>target OR cargo_in<>store_id
                    OR vehicle_owner_in<>car_owner OR cargo_version_in<>car_version THEN
                  SET why='收货车辆或仓位已变化，请重新确认'; LEAVE apply_step;
                END IF;
                IF car_locked AND car_owner<>who THEN
                  SET why='车仓已上锁，仅车主可向该仓收货'; LEAVE apply_step;
                END IF;
                IF truck_count>=truck_slots OR qty*weight_i+crate_mass>crate_limit
                    OR truck_mass+qty*weight_i+crate_mass>truck_limit*2 THEN
                  SET why='车仓格位或载重不足，请为本批货和箱体预留空间'; LEAVE apply_step;
                END IF;
                SET total_due=CAST(listing_price AS SIGNED)*qty;
                IF total_due>funds THEN SET why='可用余额不足，请重新选量'; LEAVE apply_step; END IF;
              ELSE
                CALL godogs_m3_fits(who,limit_items,bag_limit*2,slot_limit,can_fit);
                IF NOT can_fit THEN SET why='背包格位或负重不足，请重新选量'; LEAVE apply_step; END IF;
              END IF;
              SET goods_ver=CAST(JSON_EXTRACT(locked_versions,CONCAT('$."',seller,'"')) AS UNSIGNED);
              IF goods_ver IS NULL THEN SET why='箱主资产正在交接，请稍后再试'; LEAVE apply_step; END IF;
              SELECT quantity>=qty INTO asset_owned FROM phase6_player.asset_balance
                WHERE character_id=seller AND asset_kind='ITEM' AND asset_id=3103+mat_in FOR UPDATE;
              IF NOT asset_owned THEN SET why='原箱货物账目正在恢复，请稍后再试'; LEAVE apply_step; END IF;
              IF op=24 THEN
                SELECT quantity INTO seller_funds FROM phase6_player.asset_balance
                  WHERE character_id=seller AND asset_kind='CURRENCY' AND asset_id=1 FOR UPDATE;
                CALL godogs_m5_hold(seller,reserved_cash);
                IF seller_funds+total_due+reserved_cash>2147483647 THEN
                  SET why='箱主收款后余额超出限额，未扣款'; LEAVE apply_step;
                END IF;
                SET rate=listing_price,paid=total_due,funds=funds-paid,
                    destination=store_id,truck_holder=car_owner,close_code=2;
                CALL godogs_m4_crate(who,store_id,car_version+1,new_box);
                CALL godogs_m3_post(who,business,ver+1,'BUY','CURRENCY',1,-paid);
                CALL godogs_m3_post(seller,business,goods_ver+1,'REWARD','CURRENCY',1,paid);
                IF listing_qty=qty THEN
                  DELETE FROM godogs_m4_offer WHERE box_id=source_box AND kind=mat_in;
                ELSE
                  UPDATE godogs_m4_offer SET available=listing_qty-qty,line_version=current_ver+1,
                    changed_ms=instant WHERE box_id=source_box AND kind=mat_in;
                END IF;
              END IF;
              SET beneficiary=who,actual=qty;
              CALL godogs_m4_deliver(business,seller,goods_ver,source_box,
                                     who,ver,new_box,mat_in,qty,op=24);
              IF seller<>who THEN
                UPDATE phase6_player.player_owner_guard SET asset_version=goods_ver+1
                  WHERE character_id=seller AND asset_version=goods_ver;
                IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M4 seller changed'; END IF;
              END IF;
            END IF;

            IF op IN (23,24) AND NOT EXISTS(
                SELECT 1 FROM godogs_m4_offer WHERE box_id=source_box) THEN
              SET marker_id=0;
            END IF;
            UPDATE godogs_m3_box SET stock_version=current_ver+1,marker_version=marker_id,
              updated_ms=instant,opened=is_open,last_close=close_code WHERE box_id=source_box;
            SET used_box=source_box,items_out=JSON_SET(blank,CONCAT('$[',mat_in,']'),actual),
                prices_out=JSON_SET(blank,CONCAT('$[',mat_in,']'),rate);
          END;
        ELSEIF op=46 THEN
          IF mat_in NOT IN (6,7) OR qty NOT BETWEEN 1 AND 100 THEN
            SET why='请选择补给和购买数量（1 至 100）'; LEAVE apply_step;
          END IF;
          SET rate=IF(mat_in=6,ammo_price,medicine_price),paid=qty*rate,item_code=3103+mat_in;
          IF paid>funds THEN SET why='购买补给余额不足'; LEAVE apply_step; END IF;
          SET limit_items=JSON_SET(JSON_ARRAY(0,0,0,0,0,0,0,0,0),CONCAT('$[',mat_in,']'),qty);
          CALL godogs_m3_fits(who,limit_items,bag_limit*2,slot_limit,can_fit);
          IF NOT can_fit THEN SET why='背包剩余格位或负重不足'; LEAVE apply_step; END IF;
          SET actual=qty,funds=funds-paid;
          CALL godogs_m3_post(who,business,ver+1,'BUY','CURRENCY',1,-paid);
          CALL godogs_m3_post(who,business,ver+1,'BUY','ITEM',item_code,qty);
          INSERT INTO godogs_m3_stock VALUES(who,0,mat_in,qty)
            ON DUPLICATE KEY UPDATE units=units+qty;
        ELSEIF op=47 THEN
          IF qty<=0 OR NOT EXISTS(SELECT 1 FROM godogs_m3_stock WHERE owner_id=who
              AND box_id=0 AND kind=8 AND units>=qty FOR UPDATE) THEN
            SET why='请选择实际持有的印记数量'; LEAVE apply_step;
          END IF;
          CALL godogs_m5_hold(who,reserved_cash);
          IF funds+reserved_cash+qty*mark_price>2147483647 THEN
            SET why='兑换后余额超出限额'; LEAVE apply_step;
          END IF;
          SET actual=qty,rate=mark_price,paid=actual*rate,funds=funds+paid,item_code=3111;
          CALL godogs_m3_consume(who,0,8,qty);
          CALL godogs_m3_post(who,business,ver+1,'USE','ITEM',3111,-qty);
          CALL godogs_m3_post(who,business,ver+1,'REWARD','CURRENCY',1,paid);
        ELSEIF op=48 THEN
          CALL godogs_hunt(who,target,rid,op,decision_ms,scene_in,locked_versions,combat,why);
          IF why<>'' THEN LEAVE apply_step; END IF;
          SET actual=1;
        ELSEIF op=32 THEN
          UPDATE godogs_m5_life SET life_id=life_id+1,hp=100,last_attacker=0,
            last_hit=0,hit_ms=instant,healed_total=0 WHERE character_id=who;
          SET actual=1,combat=JSON_OBJECT('life_id',current_life+1);
        ELSEIF op=33 THEN
          IF px IS NULL OR pz IS NULL OR NOT EXISTS(SELECT 1 FROM godogs_m5_relic
            WHERE relic_id=remains AND space_id=target AND POW(x_cm-px,2)+POW(z_cm-pz,2)<=62500
            FOR UPDATE) THEN
            SET why='请靠近遗物至 2.5 米内'; LEAVE apply_step;
          END IF;
          CALL godogs_m5_take(who,ver,target,business,locked_versions,remains,cargo_version_in,
            mat_in,qty,tool_in,carried,bag_limit,slot_limit,relic_origin,used_box,gear_id,items_out,actual,why);
          IF why<>'' THEN LEAVE apply_step; END IF;
          IF mat_in=5 THEN SET grip=0; END IF;
          SET beneficiary=who,combat=JSON_OBJECT('remains',remains,'source',relic_origin);
        ELSEIF op=34 THEN
          IF car_owner=0 OR car_owner=who OR car_space<>target OR vehicle_owner_in<>car_owner
              OR car_version<>cargo_version_in OR car_version<>observed_version THEN
            SET why='车主、车仓或所在现场已变化'; LEAVE apply_step;
          END IF;
          CALL godogs_m5_claim(who,ver,business,car_owner,store_id,locked_versions,items_out,manifest,why);
          IF why<>'' THEN LEAVE apply_step; END IF;
          SET old_car_owner=car_owner,car_owner=who,car_locked=FALSE,actual=1,destination=store_id,
              truck_holder=who,beneficiary=who,combat=JSON_OBJECT('prior_owner',old_car_owner,'manifest',manifest);
        ELSEIF op IN (35,36) THEN
          IF px IS NULL OR pz IS NULL THEN SET why='现场位置未就绪'; LEAVE apply_step; END IF;
          CALL godogs_m5_command(who,target,business,rid,op,contract_in,site_in,ask_in,qty,
            px,pz,worker,decision_ms,locked_versions,job_out,paid,actual,why);
          IF why<>'' THEN LEAVE apply_step; END IF;
          SET rate=IF(op=35,ask_in,0),combat=JSON_OBJECT('contract',job_out);
        END IF;

        UPDATE godogs_m3_bag SET claimed=has_claim,active_slot=grip WHERE character_id=who;
        IF vehicle_write THEN
          SET car_version=car_version+1;
          UPDATE godogs_m3_vehicle SET owner_id=car_owner,space_id=car_space,
            cargo_version=car_version,door_locked=car_locked WHERE vehicle_id=car_id;
        END IF;
        UPDATE phase6_player.player_owner_guard SET asset_version=asset_version+1 WHERE character_id=who;
        IF op>=30 THEN
          SELECT quantity INTO funds FROM phase6_player.asset_balance
            WHERE character_id=who AND asset_kind='CURRENCY' AND asset_id=1 FOR UPDATE;
        END IF;
        SET accepted=TRUE;
      END;



      -- 保留原有购买与消耗查询。混单产品号仅作为共同决定的查询标识，
      -- 每类实物各写一笔扣减分录，货款只写一笔。
      IF op IN (1,2,9,10,15,19,24,46,47) THEN
        INSERT INTO phase6_player.asset_operation
          (character_id,request_id,operation_type,operation_id,product_id,quantity,
           space_id,entity_generation,result,reason,balance_after,items_after,use_state)
          VALUES(who,rid,IF(op IN (9,10,47),'USE','BUY'),business,
            IF(item_code>0,item_code,IF(op IN (9,10),3100,3101)),
            IF(op IN (9,10,24,46,47),GREATEST(qty,0),1),target,owner_epoch_in,
            IF(accepted,'committed','rejected'),IF(accepted,'','trade_rejected'),funds,
            COALESCE((SELECT SUM(quantity) FROM phase6_player.asset_balance
              WHERE character_id=who AND asset_kind='ITEM' AND
              (asset_id=item_code OR (item_code=3100 AND asset_id BETWEEN 3103 AND 3106))),0),
            IF(accepted AND op IN (9,10,47),'APPLIED','NONE'));
      END IF;
      INSERT INTO godogs_m3_order(character_id,request_id,operation_id,space_id,session_epoch,
          action_id,requested_qty,preview_version,requested_tool,requested_slot,requested_items,
          applied,reason,accepted_ms,price_version,since_ms,unit_price,actual_qty,amount,
          balance_after,cargo_version,box_id,affected_tool,receipt_items,receipt_prices,
          market_request,stall_owner,delivery_cargo,vehicle_owner,recipient,delivery_box,combat_result)
        VALUES(who,rid,business,target,sess,op,qty,quoted,tool_in,slot_in,requested,
          accepted,why,instant,IF(op IN (9,10),price_id,IF(op BETWEEN 21 AND 28,source_version,0)),
          IF(op IN (9,10),price_ms,0),rate,actual,paid,funds,car_version,
          IF(op BETWEEN 21 AND 28,source_box,used_box),gear_id,items_out,prices_out,
          market_intent,seller,destination,truck_holder,beneficiary,new_box,combat);
      -- 本条订单的全局自增号区分放置、挂牌周期。重试读取原单，不会分配新身份。
      -- 同一个挂牌周期内改价、加一条货单、部分售出均只推进箱版本。
      IF accepted AND op=21 THEN
        UPDATE godogs_m3_box SET ground_space=target,ground_site=site_in,
          placed_version=LAST_INSERT_ID(),stock_version=stock_version+1,
          marker_version=0,last_close=0,updated_ms=instant
          WHERE box_id=source_box AND held_by=who;
        IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M4 placement changed'; END IF;
      ELSEIF accepted AND start_listing THEN
        UPDATE godogs_m3_box SET marker_version=LAST_INSERT_ID() WHERE box_id=source_box;
        IF ROW_COUNT()<>1 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='M4 marker changed'; END IF;
      END IF;
    END;

    IF ticket>0 THEN
      SELECT IF(action_id=9 AND requested_tool>0,20,action_id),actual_qty,unit_price,amount,balance_after,accepted_ms,price_version,
             since_ms,receipt_items,receipt_prices,box_id,delivery_cargo,vehicle_owner,recipient,
             IFNULL(JSON_EXTRACT(combat_result,'$.receipt'),combat_result)
        INTO ticket_action,ticket_units,ticket_price,ticket_paid,ticket_funds,ticket_ms,
             ticket_version,ticket_since,items_out,prices_out,ticket_box,
             ticket_cargo,ticket_owner,ticket_recipient,combat
        FROM godogs_m3_order WHERE character_id=who AND request_id=ticket;
    END IF;

    -- 原单记录本人实际交易。当前车仓明细只发车主、同场未锁时的其他角色。
    SET carried=0,hand_qty=0,hand_mass=0,hand_items=blank;
    SELECT box_id INTO carried FROM godogs_m3_box WHERE held_by=who;
    IF carried>0 THEN
      CALL godogs_m3_contents(who,carried,0,hand_items,hand_qty,hand_mass,dummy);
      SET hand_mass=hand_mass+crate_mass;
    END IF;
    CALL godogs_m3_bag_state(who,bag_items,bag_qty,bag_mass,bag_slots_used);
    -- 车主、场景、门锁、版本和实物必须来自同一读视图。其他业务不锁车仓，
    -- 也不能把旧车主的查看权限用于交接后的新载货内容。
    SELECT v.vehicle_id,v.cargo_id,v.owner_id,v.space_id,v.cargo_version,v.door_locked,
           COUNT(p.box_id),COALESCE(SUM(p.mass),0),COALESCE(SUM(p.ore),0),
           JSON_ARRAY(COALESCE(SUM(CAST(JSON_EXTRACT(p.contents,'$."0"') AS SIGNED)),0),
                      COALESCE(SUM(CAST(JSON_EXTRACT(p.contents,'$."1"') AS SIGNED)),0),
                      COALESCE(SUM(CAST(JSON_EXTRACT(p.contents,'$."2"') AS SIGNED)),0),
                      COALESCE(SUM(CAST(JSON_EXTRACT(p.contents,'$."3"') AS SIGNED)),0))
      INTO car_id,store_id,car_owner,car_space,car_version,car_locked,
           truck_count,truck_mass,truck_qty,truck_items
      FROM godogs_m3_vehicle v LEFT JOIN godogs_m3_payload p ON p.cargo_id=v.cargo_id
      WHERE v.vehicle_id=701 GROUP BY v.vehicle_id;
    IF who<>car_owner AND (car_locked OR car_space<>target) THEN
      SET truck_items=blank,truck_qty=0;
    END IF;
    SELECT COALESCE(JSON_ARRAYAGG(JSON_OBJECT('tool_id',t.tool_id,'slot',COALESCE(t.slot_no,0),
              'kind',t.kind,'durability',t.durability,'max_durability',t.max_durability,
              'loaded',t.loaded,'capacity',p.capacity,'price',p.cost,
              'repair_cost',IF(t.durability=0 AND t.repairs<p.repair_limit AND t.max_durability>p.hp_loss,p.fee,-1),
              'next_max',IF(t.repairs<p.repair_limit,GREATEST(0,t.max_durability-p.hp_loss),0),
              'weight_half',p.weight_half,'swing_ms',p.swing_ms,'yield_count',p.yield_count,
              'silver_bp',p.silver_bp,'gold_bp',p.gold_bp,'gem_bp',p.gem_bp)),JSON_ARRAY()),
           COALESCE(MAX(IF(t.slot_no=grip,p.swing_ms,0)),0),
           COALESCE(MAX(IF(t.slot_no=grip,p.weight_half,0)),0),
           COALESCE(MAX(IF(t.slot_no=grip,p.yield_count,0)),0)
      INTO owned,beat_ms,hand_tool_mass,hand_yield
      FROM godogs_m3_tool t JOIN godogs_m3_catalog p ON p.space_id=target AND p.kind=t.kind
      WHERE t.owner_id=who AND NOT t.retired AND t.relic_id IS NULL;
    SET shop=JSON_ARRAY(),shop_prices=JSON_ARRAY(),i=1;
    WHILE i<=12 DO
      SELECT p.cost,JSON_OBJECT('tool_id',0,'slot',0,'kind',p.kind,'durability',p.base_hp,
                 'max_durability',p.base_hp,'repair_cost',IF(p.repair_limit>0,p.fee,-1),
                 'capacity',p.capacity,'price',p.cost,
                 'next_max',IF(p.repair_limit>0,p.base_hp-p.hp_loss,0),
                 'weight_half',p.weight_half,'swing_ms',p.swing_ms,'yield_count',p.yield_count,
                 'silver_bp',p.silver_bp,'gold_bp',p.gold_bp,'gem_bp',p.gem_bp)
        INTO gear_cost,template_item FROM godogs_m3_catalog p WHERE p.space_id=target AND p.kind=i;
      SET shop=JSON_ARRAY_APPEND(shop,'$',template_item),
          shop_prices=JSON_ARRAY_APPEND(shop_prices,'$',gear_cost),i=i+1;
    END WHILE;
    CALL godogs_m4_directory(who,target,market_boxes,market_entries);
    IF op=0 THEN
      SELECT quantity INTO funds FROM phase6_player.asset_balance
        WHERE character_id=who AND asset_kind='CURRENCY' AND asset_id=1;
    END IF;
    SELECT life_id,hp,last_hit INTO current_life,health,hit_key
      FROM godogs_m5_life WHERE character_id=who;
    SELECT active_slot INTO grip FROM godogs_m3_bag WHERE character_id=who;
    SELECT COALESCE(MAX(IF(kind=6,units,0)),0),COALESCE(MAX(IF(kind=7,units,0)),0),
           COALESCE(MAX(IF(kind=8,units,0)),0)
      INTO in_bag_6,in_bag_7,in_bag_8 FROM godogs_m3_stock WHERE owner_id=who AND box_id=0;
    SELECT JSON_ARRAY(COALESCE(MAX(IF(family=4,score,0)),0),COALESCE(MAX(IF(family=5,score,0)),0),
                      COALESCE(MAX(IF(family=6,score,0)),0),COALESCE(MAX(IF(family=7,score,0)),0))
      INTO training FROM godogs_combat_mastery WHERE character_id=who;
    IF health=0 THEN
      SELECT attacker_id,x_cm,z_cm,CONCAT('散矿 ',JSON_UNQUOTE(JSON_EXTRACT(initial_items,'$[0]')),' 铜 / ',
        JSON_UNQUOTE(JSON_EXTRACT(initial_items,'$[1]')),' 银 / ',
        JSON_UNQUOTE(JSON_EXTRACT(initial_items,'$[2]')),' 金 / ',
        JSON_UNQUOTE(JSON_EXTRACT(initial_items,'$[3]')),' 宝石，装备 ',JSON_LENGTH(initial_tools),' 件',
        '，备用 ',COALESCE(JSON_UNQUOTE(JSON_EXTRACT(initial_items,'$[4]')),0),
        '，恢复品 ',COALESCE(JSON_UNQUOTE(JSON_EXTRACT(initial_items,'$[5]')),0),
        '，印记 ',COALESCE(JSON_UNQUOTE(JSON_EXTRACT(initial_items,'$[6]')),0),
        IF(initial_box>0,CONCAT('，手提箱 #',initial_box),''))
        INTO dead_by,death_px,death_pz,death_text FROM godogs_m5_relic
        WHERE victim_id=who AND life_id=current_life;
    END IF;
    CALL godogs_m5_nearby(target,px,pz,nearby_relics);
    CALL godogs_m5_history(who,history);
    SET reply=JSON_OBJECT(
      'life_id',current_life,'hp',health,'killer_id',dead_by,
      'death_x',death_px,'death_z',death_pz,'death_summary',death_text,
      'last_hit',hit_key,
      'ammo',in_bag_6,'medicine',in_bag_7,'marks',in_bag_8,'mastery',training,
      'ammo_price',ammo_price,'medicine_price',medicine_price,'mark_price',mark_price,
      'hit_result',COALESCE(CAST(JSON_EXTRACT(combat,'$.hit_result') AS SIGNED),0),
      'hits',COALESCE(JSON_EXTRACT(combat,'$.hits'),JSON_ARRAY()),
      'remains',nearby_relics,'contracts',JSON_ARRAY(),'escort_entries',history,
      'victim_id',COALESCE(CAST(JSON_EXTRACT(combat,'$.victim_id') AS UNSIGNED),0),
      'victim_life',COALESCE(CAST(JSON_EXTRACT(combat,'$.victim_life') AS UNSIGNED),0),
      'victim_hp',COALESCE(CAST(JSON_EXTRACT(combat,'$.victim_hp') AS SIGNED),0),
      'damage',COALESCE(CAST(JSON_EXTRACT(combat,'$.damage') AS SIGNED),0),
      'request_id',rid,'op',op,'ok',accepted+0,'reason',why,'space_id',target,
      'owner_id',car_owner,'vehicle_id',car_id,'cargo_id',store_id,'cargo_version',car_version,
      'vehicle_space_id',car_space,'picked_up',IF(car_space>0,1,0),'locked',car_locked+0,
      'balance',funds,'start_money',initial_money,'truck_price',truck_cost,
      'unit_price',buyback,'price_version',price_id,'price_since_ms',price_ms,'prices',price_list,
      'tool',has_claim+0,'tool_kg',CEIL(hand_tool_mass/2),'ore_kg',CEIL(CAST(JSON_EXTRACT(weights,'$[0]') AS SIGNED)/2),
      'bag_ore',bag_qty,'bag_kg',CEIL(bag_mass/2),'bag_half',bag_mass,'bag_items',bag_items,
      'bag_max_kg',bag_limit,'bag_max_slots',slot_limit,'bag_slots',bag_slots_used,
      'stack_size',CAST(JSON_EXTRACT(stacks_list,'$[0]') AS SIGNED),'weights_half',weights,'stacks',stacks_list,
      'held_id',carried,'held_ore',hand_qty,'held_kg',CEIL(hand_mass/2),'held_half',hand_mass,'held_items',hand_items,
      'box_size',FLOOR((crate_limit-crate_mass)/CAST(JSON_EXTRACT(weights,'$[0]') AS SIGNED)),
      'box_kg',CEIL(crate_mass/2),'box_max_half',crate_limit,
      'cargo_ore',truck_qty,'cargo_boxes',truck_count,'cargo_kg',CEIL(truck_mass/2),
      'cargo_max_kg',truck_limit,'cargo_max_boxes',truck_slots,'cargo_half',truck_mass,'cargo_items',truck_items,
      'mine_left',deposit_qty,'mine_max',deposit_limit,'mine_batch',hand_yield,
      'mine_wait_ms',IF(refill>instant,refill-instant,0),'mine_duration_ms',beat_ms,
      'active_slot',grip,'tools',owned,'shop_tools',shop,'shop_prices',shop_prices,
      'receipt_id',ticket,'receipt_op',ticket_action,'receipt_qty',ticket_units,
      'receipt_price',ticket_price,'receipt_paid',ticket_paid,'receipt_balance',ticket_funds,
      'receipt_items',items_out,'receipt_prices',prices_out,
      'market_boxes',market_boxes,'market_entries',market_entries,'market_time_ms',instant,
      'receipt_box',ticket_box,'receipt_cargo',ticket_cargo,
      'receipt_owner',ticket_owner,'receipt_goods_owner',ticket_recipient,
      'receipt_version',ticket_version,'receipt_at_ms',ticket_ms,'receipt_since_ms',ticket_since);
    CALL godogs_hunt_view(who,target,instant,scene_in,reply);
    -- 内部版号仅在 Scene 使用。与私有实物同一事务、守卫持有期内取值。
    CALL godogs_view_revision(who,revision_now);
    SET revision_now=CONCAT(revision_now,':o:',COALESCE((SELECT offline_state
      FROM godogs_last_position WHERE character_id=who),''));
    SET reply=JSON_SET(reply,'$.scene_facts',revision_now);
    IF COALESCE(JSON_EXTRACT(scene_in,'$.bootstrap'),0)=1
        OR (op IN (35,36,48) AND accepted AND NOT old_request)
        OR COALESCE(JSON_EXTRACT(scene_in,'$.reconcile'),0)=1 THEN
      CALL godogs_scene_view(target,IF(COALESCE(JSON_EXTRACT(scene_in,'$.bootstrap'),0)=1,0,who),reply);
    END IF;
  END;
  COMMIT;
  SELECT COALESCE(reply,JSON_OBJECT('request_id',rid,'op',op,'ok',0,'reason',why));
END//
DELIMITER ;
SOURCE storage/procedures/godogs_scene.sql
SOURCE storage/procedures/godogs_combat_inbox.sql
