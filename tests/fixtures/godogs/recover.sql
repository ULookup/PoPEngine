-- 首次接受后离线并转属。按原始委托支付一次，角色原号查询不再依赖登录。
INSERT INTO godogs_bounty(space_id,hunter,hunter_life,beast_life,stage,deadline_ms,note)
VALUES(101,501,1,1,2,19999999,'旧精英委托');
CALL godogs_combat_accept(1501,501,1,101,'worker-a',2,9095,50,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'上挑',
'{"world":1,"instant":11112111,"life":1,"practice":[],"hits":[{"victim":900001013,"vlife":1,"kind":3,"damage":17,"hp":1,"actual_hp":163,"result":2,"vx":40,"vz":112}],"hunt":[],"actors":[],"skill_root":9100,"bounty":{"id":1,"hunter":501,"stage":3,"actor_life":1,"life":1,"next_ms":0,"note":"已参与"}}',
'[[1,501],[2,900001013],[4,1]]',1002);
CALL godogs_combat_execute(5);
CALL godogs_combat_order(501,9095);
CALL godogs_combat_accept(1502,502,1,101,'worker-a',2,9096,51,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'下压',
'{"world":1,"instant":11112911,"life":1,"practice":[],"hits":[{"victim":900001013,"vlife":1,"kind":3,"damage":163,"hp":0,"actual_hp":0,"result":1,"vx":40,"vz":112}],"hunt":[],"actors":[],"skill_root":9100,"bounty":{"id":1,"hunter":501,"stage":4,"actor_life":1,"life":1,"next_ms":11142911,"note":"已击败"}}',
'[[1,501],[1,502],[2,900001013],[4,1]]',1003);
CALL godogs_combat_take(0);
UPDATE phase6_player.player_character SET has_session=FALSE WHERE character_id=501;
UPDATE phase6_player.player_owner_guard SET owner_instance_id='worker-b',player_owner_epoch=2 WHERE character_id=501;
CALL godogs_combat_execute(6);
CALL godogs_combat_execute(6);
SELECT 'offline balance',character_id,quantity FROM phase6_player.asset_balance WHERE character_id=501;
SELECT 'bounty receipts',COUNT(*),SUM(delta) FROM phase6_player.asset_ledger WHERE character_id=501;
SELECT 'bounty applied',stage,payment IS NOT NULL FROM godogs_bounty WHERE hunt_id=1;
-- 已完成同号允许查询，错号、错动作、错实例不允许确认。
CALL godogs_combat_status('worker-a',101,502,9096,51);
CALL godogs_combat_status('worker-b',101,502,9096,51);
CALL godogs_combat_status('worker-a',101,502,9096,50);
CALL godogs_combat_status('worker-a',101,502,9097,51);
-- 角色归属已改变的世界事实单独隔离；当前归属的世界事件仍能复生怪物。
CALL godogs_combat_accept(0,0,0,101,'worker-a',2,9097,-2,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'',
'{"world":1,"instant":11145911,"practice":[],"hunt":[{"id":900001011,"life":1,"spawn":1}]}',
'[[1,501],[2,900001011]]',1004);
CALL godogs_combat_accept(0,0,0,101,'worker-a',2,9098,-2,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'',
'{"world":1,"instant":11145911,"practice":[],"hunt":[{"id":900001011,"life":1,"spawn":1}]}',
'[[2,900001011]]',1005);
CALL godogs_combat_execute(7);
CALL godogs_combat_execute(7);
SELECT beast_id,life_id,hp FROM godogs_beast WHERE beast_id=900001011;
CALL godogs_combat_accept(1502,502,1,101,'worker-a',2,9099,-3,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'',
'{"instant":11145911,"practice":[{"id":502,"family":5,"score":7}]}',
'[[5,502]]',1006);
CALL godogs_combat_recorded(0,6,256);
CALL godogs_combat_pending(101,502,7,0);
CALL godogs_combat_pending(101,502,8,0);
CALL godogs_combat_execute(8);
SELECT character_id,family,score FROM godogs_combat_mastery WHERE character_id=502;
UPDATE space_guard SET owner_epoch=3,worker_instance_id='worker-c' WHERE space_id=101;
CALL godogs_combat_accept(0,0,0,101,'worker-a',2,9100,-2,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'',
'{"world":1,"instant":11145911,"practice":[],"hunt":[{"id":900001012,"life":1,"spawn":1}]}',
'[[2,900001012]]',1007);
SELECT * FROM godogs_combat_capacity;
