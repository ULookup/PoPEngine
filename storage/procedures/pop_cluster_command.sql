-- 在世界主写库执行控制命令，按任期和 Space 代次校验写入并返回持久结果。

DELIMITER //
CREATE PROCEDURE IF NOT EXISTS pop_cluster_command(IN op VARCHAR(20), IN req JSON)
SQL SECURITY INVOKER
proc: BEGIN
  DECLARE space_key, old_epoch, seq_tick, db_epoch, db_tick, saved_epoch,
          term, candidate, db_term, db_candidate BIGINT UNSIGNED;
  DECLARE holder, db_holder, src, dst, current_owner, xid, pending, phase,
          rid VARCHAR(96) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE digest, saved_digest CHAR(64) CHARACTER SET ascii COLLATE ascii_bin;
  DECLARE expiry DATETIME(6);
  DECLARE result, transfer_row, evidence JSON;
  DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END;

  SET space_key=req->>'$.space', old_epoch=req->>'$.epoch',
      seq_tick=req->>'$.tick', holder=req->>'$.holder', term=req->>'$.term',
      candidate=req->>'$.candidate', src=req->>'$.instance',
      dst=req->>'$.target', xid=req->>'$.transfer_id', rid=req->>'$.release_id',
      digest=req->>'$.digest', evidence=req->'$.evidence';
  START TRANSACTION;
  IF op = 'owner' THEN
    SET result=(SELECT o.result FROM cluster_owner o WHERE space_id=space_key);
  ELSEIF op = 'check_activation' THEN
    -- 新 owner 只在已确认的主写库边界开放输入；该分支可用只读数据库账号。
    SET result = (SELECT CAST(COUNT(*) AS JSON) FROM space_guard s
      WHERE s.space_id=space_key AND s.worker_instance_id=src
        AND s.owner_epoch=old_epoch AND s.pending_transfer IS NULL
        AND ((s.owner_epoch=1 AND s.last_transfer IS NULL) OR EXISTS (
          SELECT 1 FROM space_transfer t WHERE t.transfer_id=s.last_transfer
            AND t.space_id=space_key AND t.target_instance=src
            AND t.new_epoch=old_epoch AND t.state IN ('COMMITTED','ACTIVATED','CLEANED'))));
  ELSEIF op IN ('check_freeze','check_resume') THEN
    -- 对照原操作、Space 与源代次。迟到的冻结和较老的取消均不可改变执行状态。
    SET result = (SELECT CAST(COUNT(*) AS JSON) FROM space_guard s
      JOIN space_transfer t ON t.space_id=s.space_id AND t.transfer_id=xid
      WHERE s.space_id=space_key AND s.worker_instance_id=src
        AND s.owner_epoch=old_epoch AND t.source_instance=src
        AND t.old_epoch=old_epoch AND (
          (op='check_freeze' AND s.pending_transfer=xid
           AND t.state IN ('COPYING','FROZEN')) OR
          (op='check_resume' AND s.pending_transfer IS NULL AND s.latest_cancel=xid
           AND t.state='CANCELLED')));
  ELSEIF op = 'owners' THEN
    SET result=(SELECT JSON_ARRAYAGG(page.result) FROM (
        SELECT o.result FROM cluster_owner o WHERE o.space_id>space_key
        ORDER BY o.space_id LIMIT 8) page);
  ELSEIF op = 'transfer' THEN
    SET result=(SELECT t.result FROM cluster_transfer t WHERE transfer_id=xid);
  ELSEIF op = 'active_release' THEN
    SET result=(SELECT r.result FROM cluster_release r JOIN space_guard s
      ON s.active_release=r.release_id WHERE s.space_id=space_key);
  ELSE
    -- 控制锁总在场景锁之前。锁等待结束后再读数据库实时时钟。
    IF op <> 'save' THEN
      SELECT holder_instance_id,candidate_revision,control_term,expires_at
        INTO db_holder,db_candidate,db_term,expiry FROM control_guard
        WHERE shard_id=1 FOR UPDATE;
      IF op='acquire' THEN
        IF expiry <= SYSDATE(6) THEN
          SET db_term=db_term+1;
        ELSEIF NOT ((holder <=> db_holder) AND (candidate <=> db_candidate)) THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='control lease held';
        END IF;
        UPDATE control_guard SET holder_instance_id=holder,
          candidate_revision=candidate,control_term=db_term,
          expires_at=TIMESTAMPADD(SECOND,12,SYSDATE(6)) WHERE shard_id=1;
        SET result=CAST(db_term AS JSON);
      ELSEIF expiry <= SYSDATE(6) OR NOT ((holder <=> db_holder) AND
            (candidate <=> db_candidate) AND (term <=> db_term)) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='control lease fenced';
      END IF;
    END IF;

    IF op <> 'acquire' THEN
      IF op='place' THEN
        INSERT INTO space_guard(space_id,worker_instance_id,owner_epoch,
          desired_instance) VALUES(space_key,src,1,src)
          ON DUPLICATE KEY UPDATE space_id=space_guard.space_id;
      ELSEIF op IN ('copying','frozen','commit','activate','cancel','clean') THEN
        SET space_key=(SELECT space_id FROM space_transfer WHERE transfer_id=xid);
      END IF;
      SELECT worker_instance_id,owner_epoch,pending_transfer,
             checkpoint_tick,checkpoint_digest,checkpoint_epoch
        INTO current_owner,db_epoch,pending,db_tick,saved_digest,saved_epoch
        FROM space_guard WHERE space_id=space_key FOR UPDATE;
      IF current_owner IS NULL THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='unknown Space or transfer';
      END IF;
      IF op='place' THEN
        IF src<>current_owner OR db_epoch<>1 THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Space already allocated';
        END IF;
        SET result=(SELECT o.result FROM cluster_owner o WHERE space_id=space_key);
      ELSEIF op='save' THEN
        IF NOT ((src <=> current_owner) AND (old_epoch <=> db_epoch)) OR
             seq_tick IS NULL OR digest IS NULL OR seq_tick < db_tick OR
             (saved_epoch=db_epoch AND seq_tick=db_tick AND
              NOT (saved_digest <=> digest)) THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='checkpoint writer or sequence fenced';
        END IF;
        IF pending IS NOT NULL AND EXISTS(SELECT 1 FROM space_transfer
            WHERE transfer_id=pending AND state='FROZEN') AND
            NOT ((db_tick <=> seq_tick) AND (saved_digest <=> digest)) THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='source frozen';
        END IF;
        UPDATE space_guard SET checkpoint_epoch=db_epoch,checkpoint_tick=seq_tick,
          checkpoint_digest=digest WHERE space_id=space_key;
        SET result=JSON_QUOTE(digest);
      ELSEIF op='release' THEN
        IF NOT ((src <=> current_owner) AND (old_epoch <=> db_epoch))
             OR pending IS NOT NULL THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='release writer fenced';
        END IF;
        SET result=(SELECT r.result FROM cluster_release r WHERE release_id=rid);
        IF result IS NULL THEN
          INSERT INTO space_release(release_id,space_id,ruleset_id,config_id,
            package_name) VALUES(rid,space_key,req->>'$.ruleset',
               req->>'$.config',req->>'$.package');
          UPDATE space_guard SET active_release=rid WHERE space_id=space_key;
          SET result=(SELECT r.result FROM cluster_release r WHERE release_id=rid);
        ELSEIF NOT ((result->>'$.space' <=> req->>'$.space') AND
            (result->>'$.ruleset' <=> req->>'$.ruleset') AND
            (result->>'$.config' <=> req->>'$.config') AND
            (result->>'$.package' <=> req->>'$.package')) THEN
          SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='release ID parameter conflict';
        END IF;
      ELSEIF op IN ('begin','copying','frozen','commit','activate','cancel','clean') THEN
        SELECT state INTO phase FROM space_transfer WHERE transfer_id=xid FOR UPDATE;
        SET transfer_row=(SELECT t.result FROM cluster_transfer t WHERE transfer_id=xid);
        IF op='begin' THEN
          IF phase IS NULL THEN
            IF NOT ((src <=> current_owner) AND (old_epoch <=> db_epoch)) OR
                pending IS NOT NULL OR dst=src OR EXISTS(SELECT 1 FROM space_transfer
                  WHERE space_id=space_key AND state='COMMITTED') OR EXISTS(SELECT 1 FROM avatar_transfer
                  WHERE (source_space=space_key OR target_space=space_key) AND
                    state IN ('PREPARING','COPYING')) THEN
              SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='transfer writer fenced';
            END IF;
            INSERT INTO space_transfer(transfer_id,space_id,source_instance,
              target_instance,old_epoch,new_epoch,state)
              VALUES(xid,space_key,src,dst,db_epoch,db_epoch+1,'PREPARING');
            UPDATE space_guard SET pending_transfer=xid,desired_instance=dst,
              placement_seq=placement_seq+1 WHERE space_id=space_key;
          ELSEIF NOT ((transfer_row->>'$.space' <=> req->>'$.space') AND
              (transfer_row->>'$.source' <=> src) AND
              (transfer_row->>'$.old_epoch' <=> req->>'$.epoch') AND
              (transfer_row->>'$.target' <=> dst)) THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='transfer ID parameter conflict';
          END IF;
        ELSEIF op='copying' THEN
          IF phase='PREPARING' AND pending=xid THEN
            UPDATE space_transfer SET state='COPYING' WHERE transfer_id=xid;
          ELSEIF phase NOT IN ('COPYING','FROZEN','COMMITTED','ACTIVATED') THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='copying fenced';
          END IF;
        ELSEIF op IN ('frozen','commit') THEN
          IF NOT ((transfer_row->>'$.source' <=> src) AND
              (transfer_row->>'$.old_epoch' <=> req->>'$.epoch')) THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='transfer source mismatch';
          END IF;
          IF op='frozen' AND phase='COPYING' THEN
            IF NOT ((pending <=> xid) AND (current_owner <=> src) AND
                (db_epoch <=> old_epoch) AND (db_tick <=> seq_tick) AND
                (saved_digest <=> digest)) OR digest IS NULL OR
                NOT ((evidence->>'$.instance' <=> src) AND
                     (evidence->>'$.epoch' <=> req->>'$.epoch') AND
                     (CAST(evidence->>'$.space' AS UNSIGNED) <=> space_key)) OR
                COALESCE(evidence->>'$.kind','') NOT IN ('frozen','process-exit')
                OR evidence->'$.detail' IS NULL THEN
              SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='missing cutover package or evidence';
            END IF;
            UPDATE space_transfer SET state='FROZEN',cutover_tick=seq_tick,
              recovery_digest=digest,fencing_evidence=evidence WHERE transfer_id=xid;
          ELSE
            IF phase NOT IN ('FROZEN','COMMITTED','ACTIVATED') OR
                NOT ((transfer_row->>'$.digest' <=> digest) AND
                     (transfer_row->>'$.tick' <=> req->>'$.tick') AND
                     (transfer_row->'$.evidence' <=> evidence)) THEN
              SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='transfer cutover conflict';
            END IF;
            IF op='commit' AND phase='FROZEN' THEN
              IF NOT ((pending <=> xid) AND (current_owner <=> src) AND
                      (db_epoch <=> old_epoch) AND (saved_digest <=> digest)) THEN
                SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='transfer decision fenced';
              END IF;
              UPDATE space_transfer SET state='COMMITTED' WHERE transfer_id=xid;
              UPDATE space_guard SET owner_epoch=db_epoch+1,
                worker_instance_id=transfer_row->>'$.target',pending_transfer=NULL,
                last_transfer=xid,latest_cancel=NULL WHERE space_id=space_key;
            END IF;
          END IF;
        ELSEIF op='activate' THEN
          IF phase='COMMITTED' AND pending IS NULL AND
              db_epoch=CAST(transfer_row->>'$.new_epoch' AS UNSIGNED) AND
              current_owner=transfer_row->>'$.target' THEN
            UPDATE space_transfer SET state='ACTIVATED' WHERE transfer_id=xid;
          ELSEIF phase NOT IN ('ACTIVATED','CLEANED') THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='activation fenced';
          END IF;
        ELSEIF op='clean' THEN
          IF phase='ACTIVATED' AND saved_epoch>=CAST(transfer_row->>'$.new_epoch' AS UNSIGNED)
             AND db_tick>CAST(transfer_row->>'$.tick' AS UNSIGNED)
             AND evidence->>'$.instance'=transfer_row->>'$.source'
             AND JSON_TYPE(evidence->'$.returncode')='INTEGER' THEN
            UPDATE space_transfer SET state='CLEANED' WHERE transfer_id=xid;
          ELSEIF phase<>'CLEANED' THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='source exit or successor checkpoint missing';
          END IF;
        ELSEIF op='cancel' THEN
          IF phase IN ('PREPARING','COPYING','FROZEN') AND pending=xid
              AND current_owner=transfer_row->>'$.source'
              AND db_epoch=CAST(transfer_row->>'$.old_epoch' AS UNSIGNED) THEN
            UPDATE space_guard SET pending_transfer=NULL,latest_cancel=xid,
              desired_instance=current_owner,placement_seq=placement_seq+1
              WHERE space_id=space_key;
            UPDATE space_transfer SET state='CANCELLED' WHERE transfer_id=xid;
          ELSEIF phase<>'CANCELLED' THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='committed transfer cannot cancel';
          END IF;
        END IF;
        SET result=(SELECT t.result FROM cluster_transfer t WHERE transfer_id=xid);
      ELSE
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='unknown cluster command';
      END IF;
    END IF;
  END IF;
  COMMIT;
  SELECT result;
END//
DELIMITER ;
