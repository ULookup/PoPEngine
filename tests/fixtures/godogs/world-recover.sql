-- 空场首次恢复、部分旧兽位、活动合同与委托死亡。
INSERT INTO space_guard(space_id,worker_instance_id,owner_epoch,desired_instance)
  VALUES(102,'worker-a',2,'worker-a');
CALL godogs_scene_recover(102,'worker-a',2);
DELETE FROM godogs_beast WHERE space_id=102 AND kind IN (1,3);
UPDATE godogs_beast SET life_id=6,hp=0,next_ms=12345 WHERE space_id=102 AND kind=2;
CALL godogs_scene_recover(102,'worker-a',2);
INSERT INTO godogs_m5_escort(employer_id,space_id,site_id,fee,seats,start_x,start_z,goal_x,goal_z,created_ms,deadline_ms)
  VALUES(501,101,1,10,1,5000,15000,2800,1400,100,20000);
INSERT INTO godogs_m5_slot(contract_id,seat_no,guard_id,stage,deadline_ms,last_ms,grace_left)
  VALUES(2,1,502,1,20000,110,30000);
INSERT INTO godogs_bounty(space_id,hunter,hunter_life,beast_life,stage,deadline_ms,note)
  VALUES(101,503,1,1,2,19999999,'精英委托');
INSERT INTO godogs_m5_life(character_id,hp) VALUES(999,0);
UPDATE godogs_m5_life SET hp=0 WHERE character_id IN (501,502,503);
CALL godogs_scene_recover(101,'worker-a',2);
