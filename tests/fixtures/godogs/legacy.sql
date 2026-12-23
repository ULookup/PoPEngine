-- 旧 WAL 未携带退款人，死亡涉及真实的 503 护卫和 502 雇主。旁观 901 不应参与。
INSERT INTO godogs_m5_escort(employer_id,space_id,site_id,fee,seats,start_x,start_z,goal_x,goal_z,created_ms,deadline_ms)
  VALUES(502,101,1,20,1,5000,15000,2800,1400,100,20000);
INSERT INTO godogs_m5_slot(contract_id,seat_no,guard_id,stage,deadline_ms,last_ms,grace_left)
  VALUES(2,1,503,3,20000,110,30000);
CALL godogs_combat_accept(1501,501,1,101,'worker-a',2,10101,50,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'死亡',
'{"instant":11111111,"life":1,"practice":[],"hits":[{"victim":503,"vlife":1,"kind":0,"damage":42,"hp":0,"vx":20,"vz":66}],"hunt":[],"actors":[{"id":901,"x":90,"z":66}],"skill_root":10100}',
'[[1,501],[1,503]]',1101);
SELECT 'legacy actors',seq,kind,subject_id FROM godogs_combat_subject WHERE seq=2;
CALL godogs_combat_execute(2);
CALL godogs_combat_execute(2);
SELECT contract_id,seat_no,stage,reason FROM godogs_m5_slot;
SELECT 'balance after guard death',character_id,quantity FROM phase6_player.asset_balance WHERE character_id=502;
-- 老版本的精英委托已参与者是 502，补齐领取人后同一击只能发一次赏金。
INSERT INTO godogs_bounty(space_id,hunter,hunter_life,beast_life,stage,deadline_ms,note)
VALUES(101,502,1,1,3,19999999,'旧精英委托');
CALL godogs_combat_accept(1501,501,1,101,'worker-a',2,10102,51,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'奖励',
'{"instant":11111311,"life":1,"practice":[],"hits":[{"victim":900001013,"vlife":1,"kind":3,"damage":42,"hp":0,"vx":40,"vz":112}],"hunt":[],"actors":[{"id":502,"x":40,"z":112,"online":1}],"skill_root":10100}',
'[[1,501],[2,900001013]]',1102);
SELECT 'legacy bounty',seq,kind,subject_id FROM godogs_combat_subject WHERE seq=3;
CALL godogs_combat_execute(3);
CALL godogs_combat_execute(3);
SELECT 'balance after bounty',character_id,quantity FROM phase6_player.asset_balance WHERE character_id=502;
SELECT COUNT(*),SUM(delta) FROM phase6_player.asset_ledger WHERE character_id=502;
-- 不同场景归属和代次可见性。
CALL godogs_scene_recover(101,'worker-b',2);
CALL godogs_scene_recover(101,'worker-a',2);
INSERT INTO space_transfer(transfer_id,space_id,source_instance,target_instance,old_epoch,new_epoch,state)
  VALUES('x1',101,'worker-a','worker-b',2,3,'FROZEN');
UPDATE space_guard SET pending_transfer='x1' WHERE space_id=101;
CALL godogs_scene_recover(101,'worker-b',3);
CALL godogs_scene_recover(101,'worker-other',3);
