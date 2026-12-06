-- 在世界主库维护在线订阅和有界消息窗口。组行将授权变化与收发次序串行化。
DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_community_chat(
  IN op VARCHAR(32), IN who BIGINT UNSIGNED, IN conn CHAR(32),
  IN gid BIGINT UNSIGNED, IN body_text VARCHAR(512) CHARACTER SET utf8mb4,
  IN ack_seq BIGINT UNSIGNED, OUT reply JSON)
SQL SECURITY INVOKER
chat: BEGIN
  DECLARE latest,confirmed_seq,last_sent,last_read BIGINT UNSIGNED;
  DECLARE saved_conn CHAR(32);
  DECLARE expires,window_start DATETIME(6);
  DECLARE rate INT;
  DECLARE items JSON;
  SET reply=JSON_OBJECT('status','REJECTED','reason','not_a_member');
  SELECT last_message INTO latest FROM community_group WHERE group_id=gid FOR UPDATE;
  IF latest IS NULL OR NOT EXISTS(SELECT 1 FROM community_member
      WHERE group_id=gid AND character_id=who) THEN LEAVE chat; END IF;
  SELECT connection_id,confirmed,sent,expires_at,window_started,sent_in_window
    INTO saved_conn,confirmed_seq,last_sent,expires,window_start,rate
    FROM community_subscription WHERE group_id=gid AND character_id=who FOR UPDATE;
  IF op='JOIN_CHANNEL' THEN
    IF saved_conn IS NOT NULL AND saved_conn=conn AND expires>NOW(6) THEN
      UPDATE community_subscription SET expires_at=TIMESTAMPADD(SECOND,45,NOW(6))
        WHERE group_id=gid AND character_id=who;
    ELSE
      INSERT INTO community_subscription(group_id,character_id,connection_id,confirmed,sent,
        expires_at,window_started) VALUES(gid,who,conn,latest,latest,TIMESTAMPADD(SECOND,45,NOW(6)),NOW(6))
        ON DUPLICATE KEY UPDATE connection_id=conn,confirmed=latest,sent=latest,
        expires_at=TIMESTAMPADD(SECOND,45,NOW(6)),window_started=NOW(6),sent_in_window=0;
    END IF;
    SET reply=JSON_OBJECT('status','OK','state','SUBSCRIBED','group',gid); LEAVE chat;
  END IF;
  IF saved_conn IS NULL OR saved_conn<>conn OR expires<=NOW(6) THEN
    SET reply=JSON_OBJECT('status','REJECTED','reason','subscription_closed','group',gid); LEAVE chat;
  END IF;
  IF op='LEAVE_CHANNEL' THEN
    DELETE FROM community_subscription WHERE group_id=gid AND character_id=who AND connection_id=conn;
    SET reply=JSON_OBJECT('status','OK','state','LEFT','group',gid); LEAVE chat;
  END IF;

  IF op='SEND_MESSAGE' THEN
    IF OCTET_LENGTH(body_text)=0 OR OCTET_LENGTH(body_text)>512 THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','invalid_message'); LEAVE chat;
    END IF;
    IF window_start<=TIMESTAMPADD(SECOND,-1,NOW(6)) THEN SET window_start=NOW(6),rate=0; END IF;
    IF rate>=16 THEN
      SET reply=JSON_OBJECT('status','BUSY','reason','channel_rate_limit'); LEAVE chat;
    END IF;
    SET latest=latest+1;
    -- 每组最多保留 64 条消息。落后整个窗口的订阅终止，其他连接继续收发。
    DELETE FROM community_subscription WHERE group_id=gid
      AND (expires_at<=NOW(6) OR confirmed+64<latest);
    IF NOT EXISTS(SELECT 1 FROM community_subscription WHERE group_id=gid AND character_id=who) THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','subscription_closed'); LEAVE chat;
    END IF;
    UPDATE community_group SET last_message=latest WHERE group_id=gid;
    UPDATE community_subscription SET expires_at=TIMESTAMPADD(SECOND,45,NOW(6)),
      window_started=window_start,sent_in_window=rate+1 WHERE group_id=gid AND character_id=who;
    INSERT INTO community_message VALUES(gid,latest,who,body_text);
    IF latest>64 THEN DELETE FROM community_message WHERE group_id=gid AND seq<=latest-64; END IF;
    SET reply=JSON_OBJECT('status','OK','state','ACCEPTED','group',gid,'message',latest,
      'recipients',(SELECT COUNT(*) FROM community_subscription WHERE group_id=gid));
  ELSEIF op='RECEIVE_MESSAGES' THEN
    IF ack_seq>last_sent THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','unknown_acknowledgement'); LEAVE chat;
    END IF;
    SET confirmed_seq=GREATEST(ack_seq,confirmed_seq);
    SELECT JSON_ARRAYAGG(JSON_OBJECT('id',m.seq,'sender',m.sender_id,'body',m.body)),MAX(m.seq)
      INTO items,last_read FROM
      (SELECT seq,sender_id,body FROM community_message WHERE group_id=gid AND seq>confirmed_seq
       ORDER BY seq LIMIT 4) m;
    UPDATE community_subscription SET confirmed=confirmed_seq,sent=GREATEST(last_sent,IFNULL(last_read,0)),
      expires_at=TIMESTAMPADD(SECOND,45,NOW(6)) WHERE group_id=gid AND character_id=who;
    SET reply=JSON_OBJECT('status','OK','group',gid,'messages',IFNULL(items,JSON_ARRAY()));
  END IF;
END//

CREATE PROCEDURE IF NOT EXISTS pop_community_disconnect(IN who BIGINT UNSIGNED, IN conn CHAR(32))
SQL SECURITY INVOKER
BEGIN
  DELETE FROM community_subscription WHERE character_id=who AND connection_id=conn;
  SELECT 'ok';
END//
DELIMITER ;
