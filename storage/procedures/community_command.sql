-- 将受信角色的稳定请求号、业务参数和结果共同提交，查询和在线收件读取当前状态。
DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_community(
  IN who BIGINT UNSIGNED, IN conn CHAR(32), IN op VARCHAR(32), IN rid BIGINT UNSIGNED,
  IN peer BIGINT UNSIGNED, IN gtype VARCHAR(24), IN gid BIGINT UNSIGNED,
  IN queue_key BIGINT UNSIGNED, IN ticket_key BIGINT UNSIGNED,
  IN body_text VARCHAR(512) CHARACTER SET utf8mb4, IN ack_seq BIGINT UNSIGNED)
SQL SECURITY INVOKER
request: BEGIN
  DECLARE fingerprint,saved,reply JSON;
  DECLARE retained BOOLEAN;
  DECLARE actor_lock BIGINT UNSIGNED;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;
  SET retained=op IN ('ADD_FRIEND','REMOVE_FRIEND','BLOCK','UNBLOCK','CREATE_GROUP','INVITE_MEMBER',
    'JOIN_GROUP','LEAVE_GROUP','SEND_MESSAGE','ENQUEUE','ACCEPT_MATCH','CANCEL_MATCH');
  SET TRANSACTION ISOLATION LEVEL READ COMMITTED;
  START TRANSACTION;
  work: BEGIN
    IF who=0 OR rid=0 OR CHAR_LENGTH(conn)<>32 THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','invalid_request'); LEAVE work;
    END IF;
    IF retained THEN
      INSERT IGNORE INTO community_actor VALUES(who);
      SELECT character_id INTO actor_lock FROM community_actor WHERE character_id=who FOR UPDATE;
      SET fingerprint=JSON_ARRAY(op,peer,gtype,gid,queue_key,ticket_key,
        IF(op='SEND_MESSAGE',SHA2(body_text,256),''),ack_seq);
      SELECT arguments,outcome INTO saved,reply FROM community_operation
        WHERE character_id=who AND request_id=rid;
      IF saved IS NOT NULL THEN
        IF saved<>fingerprint THEN
          SET reply=JSON_OBJECT('status','CONFLICT','reason','request_parameters_changed');
        END IF;
        LEAVE work;
      END IF;
    END IF;
    IF op IN ('ENQUEUE','ACCEPT_MATCH','CANCEL_MATCH','QUERY_MATCH') THEN
      CALL pop_community_match(op,who,gid,queue_key,ticket_key,reply);
    ELSEIF op IN ('JOIN_CHANNEL','LEAVE_CHANNEL','SEND_MESSAGE','RECEIVE_MESSAGES') THEN
      CALL pop_community_chat(op,who,conn,gid,body_text,ack_seq,reply);
    ELSE
      CALL pop_community_social(op,who,peer,gtype,gid,reply);
    END IF;
    IF retained AND JSON_UNQUOTE(JSON_EXTRACT(reply,'$.status')) IN ('OK','REJECTED') THEN
      INSERT INTO community_operation VALUES(who,rid,fingerprint,reply);
    END IF;
  END;
  COMMIT;
  SELECT reply;
END//
DELIMITER ;
