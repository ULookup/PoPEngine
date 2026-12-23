-- 同一攻击包含普通受击 990 和精英受击。990 无本地资产行，不应成为依赖。
CALL godogs_combat_accept(1501,501,1,101,'worker-a',2,9201,50,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'上挑',
'{"world":1,"instant":11122111,"life":1,"practice":[],"hits":[{"victim":900001013,"vlife":1,"kind":3,"damage":17,"hp":1,"actual_hp":163,"result":2,"vx":40,"vz":112}],"hunt":[],"actors":[],"skill_root":9200,"receipt":{"victim_id":990,"victim_life":1,"victim_hp":88,"hit_result":1,"damage":12,"hits":[{"victim_id":990,"victim_life":1,"victim_hp":88,"hit_result":1,"damage":12,"pressure":4},{"victim_id":900001013,"victim_life":1,"victim_hp":163,"hit_result":2,"damage":17,"pressure":7}]}}',
'[[1,501],[2,900001013]]',1201);
SELECT 'subjects',seq,kind,subject_id FROM godogs_combat_subject WHERE seq=2;
CALL godogs_combat_execute(2);
CALL godogs_combat_order(501,9201);
SELECT JSON_LENGTH(combat_result,'$.hits'),JSON_LENGTH(combat_result,'$.receipt.hits') FROM godogs_m3_order WHERE request_id=9201;
