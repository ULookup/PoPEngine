-- 三名独立角色。另有 901 与 902 的护送，故意不给他们战斗资产写权。
USE pop_world;
INSERT INTO space_guard(space_id,worker_instance_id,owner_epoch,desired_instance) VALUES(101,'worker-a',2,'worker-a');
INSERT INTO phase6_player.player_character VALUES(501,1501,1,1),(502,1502,1,1),(503,1503,1,1);
INSERT INTO phase6_player.player_owner_guard VALUES(501,'worker-a',1,1,1),(502,'worker-a',1,1,1),(503,'worker-a',1,1,1);
INSERT INTO admission_seat(character_id,space_id,account_id,request_id,session_epoch,connection_id,
has_avatar,state,worker_instance_id,owner_epoch,spawn_x,spawn_y,spawn_z)
SELECT character_id,101,account_id,1,1,'abc',1,'ACTIVE','worker-a',2,0,0,0 FROM phase6_player.player_character;
INSERT INTO godogs_m5_life(character_id) VALUES(501),(502),(503);
INSERT INTO phase6_player.asset_balance VALUES(501,'CURRENCY',1,100),(502,'CURRENCY',1,200),(503,'CURRENCY',1,300);
INSERT INTO godogs_m3_bag(character_id,grant_id) VALUES(501,'grant501'),(502,'grant502'),(503,'grant503');
INSERT INTO godogs_m5_escort(employer_id,space_id,site_id,fee,seats,start_x,start_z,goal_x,goal_z,created_ms,deadline_ms) VALUES(901,101,1,10,1,5000,15000,2800,1400,100,20000);
INSERT INTO godogs_m5_slot(contract_id,seat_no,guard_id,stage,deadline_ms,last_ms,grace_left) VALUES(1,1,902,3,20000,110,30000);
INSERT INTO godogs_beast(beast_id,space_id,kind,life_id,hp,max_hp,next_ms) VALUES
 (900001011,101,1,1,60,60,0),(900001012,101,2,1,70,70,0),
 (900001013,101,3,1,180,180,0),(900001014,101,4,1,145,145,0);
