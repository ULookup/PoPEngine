-- 修改世界内角色关系、邀请和成员。两方各自同意后才建立好友关系。
DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_community_social(
  IN op VARCHAR(32), IN who BIGINT UNSIGNED, IN peer BIGINT UNSIGNED,
  IN wanted_kind VARCHAR(24), IN gid BIGINT UNSIGNED, OUT reply JSON)
SQL SECURITY INVOKER
social: BEGIN
  DECLARE group_type VARCHAR(24);
  DECLARE owner_id, new_group BIGINT UNSIGNED;
  DECLARE own_friend, other_friend, own_block, other_block BOOLEAN DEFAULT FALSE;
  DECLARE invitations JSON;
  SET reply=JSON_OBJECT('status','REJECTED','reason','invalid_social_operation');

  IF op IN ('ADD_FRIEND','REMOVE_FRIEND','BLOCK','UNBLOCK','QUERY_RELATION') THEN
    IF peer=0 OR peer=who THEN LEAVE social; END IF;
    -- 始终按角色顺序取得关系锁，双方同时提交好友请求也能观察到完整结果。
    IF op<>'QUERY_RELATION' THEN
      INSERT IGNORE INTO community_relation(source_id,target_id)
        VALUES(LEAST(who,peer),GREATEST(who,peer)),(GREATEST(who,peer),LEAST(who,peer));
    END IF;
    SELECT wants_friend,blocked INTO own_friend,own_block FROM community_relation
      WHERE source_id=who AND target_id=peer FOR UPDATE;
    SELECT wants_friend,blocked INTO other_friend,other_block FROM community_relation
      WHERE source_id=peer AND target_id=who FOR UPDATE;
    IF op='ADD_FRIEND' THEN
      IF own_block OR other_block THEN
        SET reply=JSON_OBJECT('status','REJECTED','reason','relation_unavailable'); LEAVE social;
      END IF;
      UPDATE community_relation SET wants_friend=TRUE WHERE source_id=who AND target_id=peer;
      SET own_friend=TRUE;
    ELSEIF op IN ('BLOCK','REMOVE_FRIEND') THEN
      UPDATE community_relation SET wants_friend=FALSE
        WHERE (source_id=peer AND target_id=who) OR (source_id=who AND target_id=peer);
      SET own_friend=FALSE,other_friend=FALSE;
      IF op='BLOCK' THEN
        UPDATE community_relation SET blocked=TRUE WHERE source_id=who AND target_id=peer;
        SET own_block=TRUE;
      END IF;
    ELSEIF op='UNBLOCK' THEN
      UPDATE community_relation SET blocked=FALSE WHERE source_id=who AND target_id=peer;
      SET own_block=FALSE;
    END IF;
    SET reply=JSON_OBJECT('status','OK','state',CASE
      WHEN own_block THEN 'BLOCKED' WHEN own_friend AND other_friend THEN 'FRIENDS'
      WHEN own_friend THEN 'REQUESTED' WHEN other_friend THEN 'INVITED' ELSE 'NONE' END);
    LEAVE social;
  END IF;

  IF op='CREATE_GROUP' THEN
    IF wanted_kind NOT IN ('PARTY','GUILD') THEN LEAVE social; END IF;
    IF EXISTS(SELECT 1 FROM community_member WHERE character_id=who AND kind=wanted_kind) THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','already_grouped'); LEAVE social;
    END IF;
    INSERT INTO community_group(kind,leader_id) VALUES(wanted_kind,who);
    SET new_group=LAST_INSERT_ID();
    INSERT INTO community_member VALUES(new_group,who,wanted_kind);
    SET reply=JSON_OBJECT('status','OK','group',new_group,'leader',who,'members',1);
    LEAVE social;
  END IF;
  IF op='QUERY_GROUP' AND gid=0 AND wanted_kind IN ('PARTY','GUILD') THEN
    -- 角色用自己的身份发现邀请。target_id 是上次读到的组号，单次至多 64 项。
    SELECT JSON_ARRAYAGG(item.group_id) INTO invitations FROM (
      SELECT i.group_id FROM community_invite i JOIN community_group g ON i.group_id=g.group_id
        WHERE i.character_id=who AND g.kind=wanted_kind AND i.group_id>peer
        ORDER BY i.group_id LIMIT 64) item;
    SELECT group_id INTO gid FROM community_member WHERE character_id=who AND kind=wanted_kind;
    SET reply=JSON_OBJECT('status','OK','group',IFNULL(gid,0),'invites',IFNULL(invitations,JSON_ARRAY()));
    LEAVE social;
  END IF;
  SELECT kind,leader_id INTO group_type,owner_id FROM community_group WHERE group_id=gid FOR UPDATE;
  IF owner_id IS NULL THEN
    SET reply=JSON_OBJECT('status','REJECTED','reason','unknown_group'); LEAVE social;
  END IF;
  IF op='JOIN_GROUP' THEN
    IF NOT EXISTS(SELECT 1 FROM community_invite WHERE group_id=gid AND character_id=who)
       OR EXISTS(SELECT 1 FROM community_member WHERE character_id=who AND kind=group_type) THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','join_denied'); LEAVE social;
    END IF;
    IF group_type='PARTY' AND EXISTS(SELECT 1 FROM community_applicant a JOIN community_ticket t
      ON t.ticket_id=a.ticket_id WHERE t.party_id=gid AND a.active) THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','party_in_match'); LEAVE social;
    END IF;
    INSERT INTO community_member VALUES(gid,who,group_type);
    DELETE FROM community_invite WHERE group_id=gid AND character_id=who;
  ELSE
    IF NOT EXISTS(SELECT 1 FROM community_member WHERE group_id=gid AND character_id=who) THEN
      SET reply=JSON_OBJECT('status','REJECTED','reason','not_a_member'); LEAVE social;
    END IF;
    IF op='INVITE_MEMBER' THEN
      IF owner_id<>who OR peer=0 OR peer=who OR EXISTS(SELECT 1 FROM community_relation
        WHERE blocked AND ((source_id=who AND target_id=peer) OR (source_id=peer AND target_id=who))) THEN
        SET reply=JSON_OBJECT('status','REJECTED','reason','invite_denied'); LEAVE social;
      END IF;
      INSERT IGNORE INTO community_invite VALUES(gid,peer);
    ELSEIF op='LEAVE_GROUP' THEN
      IF group_type='PARTY' AND EXISTS(SELECT 1 FROM community_applicant a JOIN community_ticket t
        ON t.ticket_id=a.ticket_id WHERE t.party_id=gid AND a.active) THEN
        SET reply=JSON_OBJECT('status','REJECTED','reason','cancel_match_first'); LEAVE social;
      END IF;
      DELETE FROM community_member WHERE group_id=gid AND character_id=who;
      IF owner_id=who THEN
        SELECT MIN(character_id) INTO owner_id FROM community_member WHERE group_id=gid;
        IF owner_id IS NULL THEN
          DELETE FROM community_group WHERE group_id=gid;
        ELSE
          UPDATE community_group SET leader_id=owner_id WHERE group_id=gid;
        END IF;
      END IF;
    ELSEIF op<>'QUERY_GROUP' THEN LEAVE social;
    END IF;
  END IF;
  SET reply=JSON_OBJECT('status','OK','group',gid,'leader',IFNULL(owner_id,0),
    'members',(SELECT COUNT(*) FROM community_member WHERE group_id=gid));
END//
DELIMITER ;
