-- 安装到 Platform 所属 World 的业务库，保存可信积分、冻结名次、邮件和可靠投递。
SOURCE storage/season_events.sql

CREATE TABLE IF NOT EXISTS season_period (
  period_id BIGINT UNSIGNED PRIMARY KEY,
  manifest JSON NOT NULL,
  state ENUM('OPEN','CLOSING','SEALED') NOT NULL DEFAULT 'OPEN',
  revision BIGINT UNSIGNED NOT NULL DEFAULT 1,
  KEY closing(state,period_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS season_source (
  period_id BIGINT UNSIGNED NOT NULL, source_id BIGINT UNSIGNED NOT NULL,
  final_seq BIGINT UNSIGNED NULL, received BIGINT UNSIGNED NOT NULL DEFAULT 0,
  highest_seq BIGINT UNSIGNED NOT NULL DEFAULT 0,
  PRIMARY KEY(period_id,source_id),
  FOREIGN KEY(period_id) REFERENCES season_period(period_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS season_score_input (
  period_id BIGINT UNSIGNED NOT NULL, source_id BIGINT UNSIGNED NOT NULL,
  source_seq BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  points BIGINT NOT NULL, PRIMARY KEY(period_id,source_id,source_seq),
  FOREIGN KEY(period_id,source_id) REFERENCES season_source(period_id,source_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS season_total (
  period_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  points BIGINT NOT NULL, PRIMARY KEY(period_id,character_id),
  KEY standings(period_id,points DESC,character_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS season_standing (
  period_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  points BIGINT NOT NULL, place_no BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(period_id,character_id), KEY final_order(period_id,place_no,character_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS season_prize (
  period_id BIGINT UNSIGNED NOT NULL, place_no BIGINT UNSIGNED NOT NULL,
  asset_kind ENUM('ITEM','CURRENCY') NOT NULL, asset_id BIGINT UNSIGNED NOT NULL,
  quantity BIGINT UNSIGNED NOT NULL, body VARCHAR(384) NOT NULL,
  expires_at BIGINT UNSIGNED NOT NULL, PRIMARY KEY(period_id,place_no),
  FOREIGN KEY(period_id) REFERENCES season_period(period_id),
  CHECK (place_no>0 AND asset_id>0 AND quantity>0 AND expires_at>0)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS season_mail (
  mail_seq BIGINT UNSIGNED PRIMARY KEY AUTO_INCREMENT,
  grant_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  receipt_key CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  character_id BIGINT UNSIGNED NOT NULL, body VARCHAR(384) NOT NULL,
  asset_kind ENUM('ITEM','CURRENCY') NOT NULL, asset_id BIGINT UNSIGNED NOT NULL,
  quantity BIGINT UNSIGNED NOT NULL, expires_at BIGINT UNSIGNED NOT NULL,
  state ENUM('pending','ready','revoked','claimed') NOT NULL DEFAULT 'pending',
  KEY mailbox(character_id,mail_seq)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

DELIMITER //
-- 来源集合与名次奖励由游戏在开赛时提交。相同周期号只能重用同一份清单。
CREATE PROCEDURE IF NOT EXISTS pop_season_open(IN period_key BIGINT UNSIGNED,
    IN sources JSON, IN prizes JSON)
SQL SECURITY INVOKER
BEGIN
  DECLARE existing JSON;
  DECLARE config JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  IF period_key=0 OR sources IS NULL OR JSON_TYPE(sources)<>'ARRAY'
      OR JSON_LENGTH(sources) NOT BETWEEN 1 AND 256 OR prizes IS NULL
      OR JSON_TYPE(prizes)<>'ARRAY' OR JSON_LENGTH(prizes)>1024 THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid_period';
  END IF;
  SET config=JSON_OBJECT('sources',sources,'prizes',prizes);
  START TRANSACTION;
  INSERT INTO season_period(period_id,manifest) VALUES(period_key,config)
    ON DUPLICATE KEY UPDATE period_id=period_key;
  SELECT manifest INTO existing FROM season_period WHERE period_id=period_key FOR UPDATE;
  IF existing<>config THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='period_conflict'; END IF;
  IF NOT EXISTS(SELECT 1 FROM season_source WHERE period_id=period_key) THEN
    INSERT INTO season_source(period_id,source_id)
      SELECT period_key,j.src FROM JSON_TABLE(sources,'$[*]' COLUMNS(
        src BIGINT UNSIGNED PATH '$' ERROR ON ERROR)) j;
    IF EXISTS(SELECT 1 FROM season_source WHERE period_id=period_key AND source_id=0)
      THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid_source'; END IF;
    INSERT INTO season_prize SELECT period_key,j.place_no,j.kind,j.asset,j.qty,j.body,j.until_ts
      FROM JSON_TABLE(prizes,'$[*]' COLUMNS(place_no BIGINT UNSIGNED PATH '$.rank',
        kind VARCHAR(10) PATH '$.kind',asset BIGINT UNSIGNED PATH '$.asset',
        qty BIGINT UNSIGNED PATH '$.quantity',body VARCHAR(384) PATH '$.body',
        until_ts BIGINT UNSIGNED PATH '$.expires')) j;
  END IF;
  COMMIT;
  SELECT 'ok';
END//

-- 来自游戏的持久连续序号从一开始；乱序及重复投递不影响最终积分。
CREATE PROCEDURE IF NOT EXISTS pop_season_score(IN period_key BIGINT UNSIGNED,
    IN src BIGINT UNSIGNED, IN seq BIGINT UNSIGNED, IN who BIGINT UNSIGNED, IN delta BIGINT)
SQL SECURITY INVOKER
BEGIN
  DECLARE phase VARCHAR(16);
  DECLARE last_seq, total_seen, prior_who BIGINT UNSIGNED;
  DECLARE prior_points BIGINT;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT state INTO phase FROM season_period WHERE period_id=period_key FOR UPDATE;
  SELECT final_seq,received INTO last_seq,total_seen FROM season_source
    WHERE period_id=period_key AND source_id=src;
  SELECT character_id,points INTO prior_who,prior_points FROM season_score_input
    WHERE period_id=period_key AND source_id=src AND source_seq=seq;
  IF total_seen IS NULL OR seq=0 OR who=0 OR delta IS NULL THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid_score';
  ELSEIF prior_who IS NOT NULL THEN
    IF prior_who<>who OR prior_points<>delta THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='score_conflict';
    END IF;
  ELSE
    IF phase='SEALED' OR seq>last_seq THEN
      SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='past_source_cutoff';
    END IF;
    INSERT INTO season_score_input VALUES(period_key,src,seq,who,delta);
    INSERT INTO season_total VALUES(period_key,who,delta)
      ON DUPLICATE KEY UPDATE points=points+delta;
    UPDATE season_source SET received=received+1,highest_seq=GREATEST(highest_seq,seq)
      WHERE period_id=period_key AND source_id=src;
    UPDATE season_period SET revision=revision+1 WHERE period_id=period_key;
  END IF;
  COMMIT;
  SELECT 'ok';
END//

-- 来源从自身持久日志提交赛季最后一个序号；空来源明确提交零。
CREATE PROCEDURE IF NOT EXISTS pop_season_cutoff(IN period_key BIGINT UNSIGNED,
    IN src BIGINT UNSIGNED, IN end_seq BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE phase VARCHAR(16);
  DECLARE highest,prev BIGINT UNSIGNED;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT state INTO phase FROM season_period WHERE period_id=period_key FOR UPDATE;
  SELECT highest_seq,final_seq INTO highest,prev FROM season_source
    WHERE period_id=period_key AND source_id=src;
  IF highest IS NULL OR end_seq IS NULL OR end_seq<highest OR end_seq<>prev THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid_cutoff';
  END IF;
  UPDATE season_source SET final_seq=end_seq WHERE period_id=period_key AND source_id=src;
  COMMIT;
  SELECT 'ok';
END//

-- 借用调用者事务，安装不可变附件并在同一提交内创建授权事件。
CREATE PROCEDURE IF NOT EXISTS pop_season_put_mail(IN gid CHAR(32), IN who BIGINT UNSIGNED,
    IN content VARCHAR(384), IN kind_value VARCHAR(12), IN asset BIGINT UNSIGNED,
    IN qty BIGINT UNSIGNED, IN until_ts BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE payload_value JSON;
  DECLARE receipt CHAR(64);
  IF NOT REGEXP_LIKE(gid,'^[a-f0-9]{32}$','c') OR who=0 OR asset=0 OR qty=0
      OR until_ts=0 OR kind_value NOT IN ('CURRENCY','ITEM') THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='invalid_mail';
  END IF;
  INSERT INTO season_mail(grant_id,receipt_key,character_id,body,asset_kind,asset_id,quantity,expires_at)
    VALUES(gid,LOWER(HEX(RANDOM_BYTES(32))),who,content,kind_value,asset,qty,until_ts)
    ON DUPLICATE KEY UPDATE grant_id=gid;
  IF NOT EXISTS(SELECT 1 FROM season_mail WHERE grant_id=gid AND character_id=who
      AND BINARY body=BINARY content AND asset_kind=kind_value AND asset_id=asset
      AND quantity=qty AND expires_at=until_ts) THEN
    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='mail_conflict';
  END IF;
  SELECT receipt_key INTO receipt FROM season_mail WHERE grant_id=gid;
  SET payload_value=JSON_OBJECT('kind','install','id',gid,'who',who,'receipt',receipt,'asset_kind',kind_value,
    'asset',asset,'quantity',qty,'expires',until_ts);
  INSERT INTO season_event(event_id,character_id,kind,payload)
    VALUES(CONCAT('install:',gid),who,'install',payload_value)
    ON DUPLICATE KEY UPDATE event_id=event_id;
END//

-- 普通游戏邮件可直接复用赛季奖励的授权安装事务。
CREATE PROCEDURE IF NOT EXISTS pop_season_create_mail(IN gid CHAR(32), IN who BIGINT UNSIGNED,
    IN content VARCHAR(384), IN kind_value VARCHAR(12), IN asset BIGINT UNSIGNED,
    IN qty BIGINT UNSIGNED, IN until_ts BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  CALL pop_season_put_mail(gid,who,content,kind_value,asset,qty,until_ts);
  COMMIT;
  SELECT 'ok';
END//

-- 发起者使用已登记的稳定授权，最终显示状态取角色库对撤销与领取的排序。
CREATE PROCEDURE IF NOT EXISTS pop_season_revoke(IN gid CHAR(32))
SQL SECURITY INVOKER
BEGIN
  DECLARE who BIGINT UNSIGNED;
  DECLARE receipt CHAR(64);
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT character_id,receipt_key INTO who,receipt FROM season_mail WHERE grant_id=gid FOR UPDATE;
  IF who IS NULL THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='missing_mail'; END IF;
  INSERT INTO season_event(event_id,character_id,kind,payload)
    VALUES(CONCAT('revoke:',gid),who,'revoke',
      JSON_OBJECT('kind','revoke','id',gid,'who',who,'receipt',receipt))
    ON DUPLICATE KEY UPDATE event_id=event_id;
  COMMIT;
  SELECT 'ok';
END//
DELIMITER ;

CREATE TABLE IF NOT EXISTS season_award (
  period_id BIGINT UNSIGNED NOT NULL,character_id BIGINT UNSIGNED NOT NULL,
  place_no BIGINT UNSIGNED NOT NULL,grant_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  published BOOLEAN NOT NULL DEFAULT FALSE,
  PRIMARY KEY(period_id,character_id),KEY unpublished(published,period_id,character_id)
) ENGINE=InnoDB;

DELIMITER //
-- 完整收到所有已登记来源的连续区间后冻结名次；同分者共享比赛名次。
CREATE PROCEDURE IF NOT EXISTS pop_season_close(IN period_key BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE phase VARCHAR(16);
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT state INTO phase FROM season_period WHERE period_id=period_key FOR UPDATE;
  IF phase IS NULL THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='missing_period'; END IF;
  IF phase<>'SEALED' THEN
    IF EXISTS(SELECT 1 FROM season_source WHERE period_id=period_key
        AND (final_seq IS NULL OR received<>final_seq)) THEN
      UPDATE season_period SET revision=revision+(state='OPEN'),state='CLOSING'
        WHERE period_id=period_key;
      SET phase='CLOSING';
    ELSE
      INSERT INTO season_standing
        SELECT period_key,character_id,points,RANK() OVER(ORDER BY points DESC)
        FROM season_total WHERE period_id=period_key;
      INSERT INTO season_award(period_id,character_id,place_no,grant_id)
        SELECT period_key,s.character_id,s.place_no,REPLACE(UUID(),'-','') FROM season_standing s
        JOIN season_prize p USING(period_id,place_no) WHERE s.period_id=period_key;
      UPDATE season_period SET revision=revision+1,state='SEALED' WHERE period_id=period_key;
      SET phase='SEALED';
    END IF;
  END IF;
  COMMIT;
  SELECT phase;
END//

-- 消息泵先冻结就绪的赛季，再逐笔生成已封存计划中的邮件。重启使用原授权号。
CREATE PROCEDURE IF NOT EXISTS pop_season_progress()
SQL SECURITY INVOKER
progress: BEGIN
  DECLARE period_key,who,asset,qty,expires BIGINT UNSIGNED;
  DECLARE gid CHAR(32);
  DECLARE content VARCHAR(384);
  DECLARE kind_value VARCHAR(12);
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SELECT p.period_id INTO period_key FROM season_period p WHERE p.state='CLOSING'
    AND NOT EXISTS(SELECT 1 FROM season_source s WHERE s.period_id=p.period_id
      AND (s.final_seq IS NULL OR s.received<>s.final_seq)) ORDER BY p.period_id LIMIT 1;
  IF period_key IS NOT NULL THEN CALL pop_season_close(period_key); LEAVE progress; END IF;
  START TRANSACTION;
  SELECT a.period_id,a.character_id,a.grant_id,p.body,p.asset_kind,p.asset_id,p.quantity,p.expires_at
    INTO period_key,who,gid,content,kind_value,asset,qty,expires
    FROM season_award a JOIN season_prize p USING(period_id,place_no) WHERE NOT a.published
    ORDER BY a.period_id,a.character_id LIMIT 1 FOR UPDATE SKIP LOCKED;
  IF gid IS NOT NULL THEN
    CALL pop_season_put_mail(gid,who,content,kind_value,asset,qty,expires);
    UPDATE season_award SET published=TRUE WHERE period_id=period_key AND character_id=who;
  END IF;
  COMMIT;
  SELECT IF(gid IS NULL,'idle','published');
END//

-- 带修订的只读分页结果；读取期间封榜或新积分等待本次共享锁。
CREATE PROCEDURE IF NOT EXISTS pop_season_ranks(IN period_key BIGINT UNSIGNED,
    IN page_offset BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE phase VARCHAR(16);
  DECLARE ver BIGINT UNSIGNED;
  DECLARE result JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  SELECT state,revision INTO phase,ver FROM season_period WHERE period_id=period_key FOR SHARE;
  IF phase='SEALED' THEN
    SELECT JSON_ARRAYAGG(JSON_ARRAY(q.place_no,q.character_id,q.points)) INTO result
      FROM (SELECT place_no,character_id,points FROM season_standing WHERE period_id=period_key
        ORDER BY place_no,character_id LIMIT 17 OFFSET page_offset) q;
  ELSE
    SELECT JSON_ARRAYAGG(JSON_ARRAY(q.place_no,q.character_id,q.points)) INTO result
      FROM (SELECT RANK() OVER(ORDER BY points DESC) AS place_no,character_id,points
        FROM season_total WHERE period_id=period_key
        ORDER BY points DESC,character_id LIMIT 17 OFFSET page_offset) q;
  END IF;
  COMMIT;
  SELECT IF(phase IS NULL,NULL,JSON_OBJECT('state',phase,'revision',ver,'rows',IFNULL(result,JSON_ARRAY())));
END//

-- 角色库的授权状态事实可重复投递。终态来源由角色事务锁保证唯一。
CREATE PROCEDURE IF NOT EXISTS pop_season_display(IN envelope JSON,IN shard_count INT UNSIGNED)
SQL SECURITY INVOKER
display_event: BEGIN
  DECLARE evt JSON;
  DECLARE kind_value VARCHAR(12);
  DECLARE gid CHAR(32);
  DECLARE who,shard_id BIGINT UNSIGNED;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET evt=envelope->'$.event', shard_id=envelope->>'$.shard';
  SET kind_value=evt->>'$.kind',gid=evt->>'$.id',who=evt->>'$.who';
  START TRANSACTION;
  IF shard_count=0 OR shard_id IS NULL OR shard_id<>MOD(who,shard_count)
      OR kind_value NOT IN ('ready','revoked','claimed') OR NOT EXISTS(
    SELECT 1 FROM season_mail WHERE grant_id=gid AND character_id=who AND receipt_key=evt->>'$.receipt') THEN
    ROLLBACK; SELECT 'invalid'; LEAVE display_event;
  END IF;
  UPDATE season_mail SET state=kind_value WHERE grant_id=gid
    AND (state='pending' OR (state='ready' AND kind_value IN ('revoked','claimed')));
  INSERT INTO season_inbox(event_id,character_id) VALUES(CONCAT(kind_value,':',gid),who)
    ON DUPLICATE KEY UPDATE event_id=event_id;
  COMMIT;
  SELECT 'ok';
END//
DELIMITER ;
