-- 在 Market 所在主写库安装交易规则、稳定请求、不可逆决定和参与方命令。
SOURCE storage/market_events.sql
CREATE TABLE IF NOT EXISTS market_policy (
  item_id BIGINT UNSIGNED NOT NULL, currency_id BIGINT UNSIGNED NOT NULL,
  individual BOOLEAN NOT NULL, min_price BIGINT UNSIGNED NOT NULL,
  max_price BIGINT UNSIGNED NOT NULL, max_quantity BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(item_id,currency_id,individual),
  CHECK(min_price<=max_price AND min_price>0 AND max_quantity>0)
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS market_order (
  listing BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  trade CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL UNIQUE,
  seller BIGINT UNSIGNED NOT NULL, buyer BIGINT UNSIGNED NOT NULL DEFAULT 0,
  item BIGINT UNSIGNED NOT NULL, amount BIGINT UNSIGNED NOT NULL,
  currency BIGINT UNSIGNED NOT NULL, price BIGINT UNSIGNED NOT NULL,
  custody CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  individual BOOLEAN NOT NULL, attributes JSON,
  state ENUM('PREPARING','LISTED','COMMIT_DECIDED','ABORT_DECIDED','COMPLETED','ABORTED')
    NOT NULL DEFAULT 'PREPARING',
  seller_ready BOOLEAN NOT NULL DEFAULT FALSE, buyer_ready BOOLEAN NOT NULL DEFAULT FALSE,
  seller_done BOOLEAN NOT NULL DEFAULT FALSE, buyer_done BOOLEAN NOT NULL DEFAULT FALSE,
  KEY open_market(state,listing)
) ENGINE=InnoDB;
CREATE TABLE IF NOT EXISTS market_request (
  actor BIGINT UNSIGNED NOT NULL, rid BIGINT UNSIGNED NOT NULL,
  parameters JSON NOT NULL, trade CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  code VARCHAR(24) NOT NULL DEFAULT 'OK', PRIMARY KEY(actor,rid)
) ENGINE=InnoDB;
CREATE OR REPLACE VIEW market_public_order AS
  SELECT trade,listing,state,seller,buyer,JSON_OBJECT('trade',trade,'state',state,'seller',seller,
    'buyer',buyer,'item',item,'amount',amount,'currency',currency,'price',price,
    'custody',custody,'individual',CAST(individual AS UNSIGNED),'cursor',listing) AS value
  FROM market_order;

DELIMITER //
-- 持有订单行锁的协调事务在同一次提交内写入参与方命令。
CREATE PROCEDURE IF NOT EXISTS pop_market_enqueue(IN tid CHAR(32),
    IN who BIGINT UNSIGNED, IN stage_name VARCHAR(12))
SQL SECURITY INVOKER
BEGIN
  DECLARE eid VARCHAR(96);
  SET eid=CONCAT(tid,':',who,':',stage_name);
  INSERT INTO market_outbox(event_id,recipient,body)
    SELECT eid,who,JSON_OBJECT('id',eid,'trade',trade,'who',who,'stage',stage_name,
      'seller',seller,'buyer',buyer,'item',item,'quantity',amount,'currency',currency,
      'receipt_key',LOWER(HEX(RANDOM_BYTES(16))),
      'price',price,'custody',custody,'individual',CAST(individual AS UNSIGNED),'attributes',attributes)
    FROM market_order WHERE trade=tid AND who>0
    ON DUPLICATE KEY UPDATE event_id=eid;
END//

-- 决定一经记录，只能重发当前决定，不再受取消或迟到的预留回复影响。
CREATE PROCEDURE IF NOT EXISTS pop_market_decide(IN tid CHAR(32),IN direction VARCHAR(12))
SQL SECURITY INVOKER
BEGIN
  DECLARE s,b BIGINT UNSIGNED;
  UPDATE market_order SET state=IF(direction='COMMIT','COMMIT_DECIDED','ABORT_DECIDED')
    WHERE trade=tid AND state IN ('PREPARING','LISTED');
  IF ROW_COUNT()=1 THEN
    SELECT seller,buyer INTO s,b FROM market_order WHERE trade=tid;
    CALL pop_market_enqueue(tid,s,direction);
    IF b>0 THEN CALL pop_market_enqueue(tid,b,direction); END IF;
  END IF;
END//

-- 市场命令先登记稳定请求；未知提交重试时沿相同订单和参数读取实际进度。
CREATE PROCEDURE IF NOT EXISTS pop_market_command(IN act VARCHAR(12),IN who BIGINT UNSIGNED,
    IN rid BIGINT UNSIGNED,IN order_key VARCHAR(32),IN item_key BIGINT UNSIGNED,
    IN amount_in BIGINT UNSIGNED,IN money BIGINT UNSIGNED,IN total BIGINT UNSIGNED,
    IN piece VARCHAR(32),IN candidate CHAR(32),IN after_id BIGINT UNSIGNED)
SQL SECURITY INVOKER
BEGIN
  DECLARE tid CHAR(32) DEFAULT '';
  DECLARE s,b BIGINT UNSIGNED;
  DECLARE st VARCHAR(20);
  DECLARE code_value VARCHAR(24) DEFAULT 'OK';
  DECLARE params,original,rows_value JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  START TRANSACTION;
  work: BEGIN
    IF act='LIST' THEN
      SELECT JSON_ARRAYAGG(value) INTO rows_value FROM
        (SELECT value FROM market_public_order WHERE state='LISTED' AND listing>after_id
         ORDER BY listing LIMIT 32) AS page;
      LEAVE work;
    END IF;
    IF act='QUERY' THEN
      SET tid=order_key;
      IF tid='' THEN SELECT trade,code INTO tid,code_value FROM market_request
        WHERE actor=who AND market_request.rid=rid; END IF;
      IF code_value<>'OK' THEN LEAVE work; END IF;
      IF NOT EXISTS(SELECT 1 FROM market_order WHERE trade=tid
          AND (state='LISTED' OR seller=who OR buyer=who)) THEN
        SET code_value='NOT_FOUND'; END IF;
      LEAVE work;
    END IF;
    IF act NOT IN ('CREATE','BUY','CANCEL') OR who=0 OR rid=0 THEN
      SET code_value='INVALID'; LEAVE work; END IF;
    SET params=JSON_ARRAY(act,order_key,item_key,amount_in,money,total,piece),
        tid=IF(act='CREATE',candidate,order_key);
    INSERT INTO market_request(actor,rid,parameters,trade) VALUES(who,rid,params,tid)
      ON DUPLICATE KEY UPDATE actor=who;
    SELECT parameters,trade,code INTO original,tid,code_value FROM market_request
      WHERE actor=who AND market_request.rid=rid FOR UPDATE;
    IF original<>params THEN SET code_value='CONFLICT'; LEAVE work; END IF;
    IF code_value<>'OK' THEN LEAVE work; END IF;
    IF act='CREATE' THEN
      IF NOT EXISTS(SELECT 1 FROM market_order WHERE trade=tid) THEN
        IF NOT EXISTS(SELECT 1 FROM market_policy WHERE item_id=item_key AND currency_id=money
            AND individual=(piece<>'') AND total BETWEEN min_price AND max_price
            AND amount_in BETWEEN 1 AND max_quantity AND (piece='' OR amount_in=1)) THEN
          SET code_value='NOT_ALLOWED';
        ELSE
          INSERT INTO market_order(trade,seller,item,amount,currency,price,custody,individual)
            VALUES(tid,who,item_key,amount_in,money,total,IF(piece='',tid,piece),piece<>'');
          CALL pop_market_enqueue(tid,who,'PREPARE');
        END IF;
      END IF;
    ELSE
      SELECT state,seller,buyer INTO st,s,b FROM market_order WHERE trade=tid FOR UPDATE;
      IF st IS NULL THEN SET code_value='NOT_FOUND';
      ELSEIF act='BUY' THEN
        IF who=s THEN SET code_value='DENIED';
        ELSEIF b=who THEN SET code_value='OK';
        ELSEIF st<>'LISTED' THEN SET code_value='NOT_LISTED';
        ELSE
          UPDATE market_order SET buyer=who,state='PREPARING' WHERE trade=tid;
          CALL pop_market_enqueue(tid,who,'PREPARE');
        END IF;
      ELSEIF who<>s AND who<>b THEN SET code_value='DENIED';
      ELSEIF st IN ('PREPARING','LISTED') THEN CALL pop_market_decide(tid,'ABORT');
      END IF;
    END IF;
    UPDATE market_request SET code=code_value WHERE actor=who AND market_request.rid=rid;
  END;
  IF act<>'LIST' AND code_value='OK' THEN
    SELECT JSON_ARRAY(value) INTO rows_value FROM market_public_order WHERE trade=tid;
  END IF;
  COMMIT;
  SELECT JSON_OBJECT('code',code_value,'orders',IFNULL(rows_value,JSON_ARRAY()));
END//

-- 角色分片已持久回复。仅双方完成后开放成交，各种重复乱序回复均读取当前决定。
CREATE PROCEDURE IF NOT EXISTS pop_market_ack(IN msg JSON)
SQL SECURITY INVOKER
receipt: BEGIN
  DECLARE tid CHAR(32); DECLARE who,s,b BIGINT UNSIGNED;
  DECLARE cmd,answer,st VARCHAR(20);
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET tid=msg->>'$.trade',who=msg->>'$.who',cmd=msg->>'$.stage',answer=msg->>'$.outcome';
  START TRANSACTION;
  SELECT seller,buyer,state INTO s,b,st FROM market_order WHERE trade=tid FOR UPDATE;
  -- 角色受信持久回执须指向同一参与方和阶段，并出示随该指令发出的随机回复凭据。
  IF st IS NULL OR who IS NULL OR cmd IS NULL OR answer IS NULL OR who NOT IN (s,b)
      OR JSON_STORAGE_SIZE(msg->'$.attributes')>2048
      OR NOT ((cmd='PREPARE' AND answer IN ('RESERVED','REJECTED')) OR
              (cmd='COMMIT' AND answer='COMMITTED') OR (cmd='ABORT' AND answer='RELEASED'))
      OR NOT EXISTS(SELECT 1 FROM market_outbox WHERE event_id=CONCAT(tid,':',who,':',cmd)
          AND msg->>'$.id'=CONCAT(event_id,':reply')
          AND BINARY body->>'$.receipt_key'=BINARY msg->>'$.receipt_key') THEN
    ROLLBACK; SELECT 0; LEAVE receipt; END IF;
  IF cmd='PREPARE' AND st='PREPARING' THEN
    IF answer='RESERVED' THEN
      UPDATE market_order SET seller_ready=seller_ready OR who=s,buyer_ready=buyer_ready OR who=b,
        attributes=IF(who=s,msg->'$.attributes',attributes)
        WHERE trade=tid;
      IF b=0 THEN UPDATE market_order SET state='LISTED' WHERE trade=tid;
      ELSEIF EXISTS(SELECT 1 FROM market_order WHERE trade=tid AND seller_ready AND buyer_ready)
        THEN CALL pop_market_decide(tid,'COMMIT'); END IF;
    ELSEIF answer='REJECTED' THEN CALL pop_market_decide(tid,'ABORT'); END IF;
  ELSEIF (cmd='COMMIT' AND st='COMMIT_DECIDED' AND answer='COMMITTED') OR
         (cmd='ABORT' AND st='ABORT_DECIDED' AND answer='RELEASED') THEN
    UPDATE market_order SET seller_done=seller_done OR who=s,buyer_done=buyer_done OR who=b
      WHERE trade=tid;
    UPDATE market_order SET state=IF(cmd='COMMIT','COMPLETED','ABORTED')
      WHERE trade=tid AND seller_done AND (buyer_done OR buyer=0);
  END IF;
  COMMIT;
  SELECT 1;
END//
DELIMITER ;
