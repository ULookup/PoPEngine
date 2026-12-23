-- 在 sample.sql 之后独立执行。SQL 已占位，主场还没有收到玩家 502 的回投。
CALL godogs_trade(1501,501,1,101,'worker-a',2,20001,35,1,0,1,0,0,'[0,0,0,0]',1,0,0,0,25,0,0,0,0,'',
'{"world":1,"life":1,"instant":20000000,"x":40,"z":112,"contract":0,"actors":[],"hits":[],"hunt":[]}');
CALL godogs_trade(1501,501,1,101,'worker-a',2,20001,35,1,0,1,0,0,'[0,0,0,0]',1,0,0,0,25,0,0,0,0,'',
'{"world":1,"life":1,"instant":20000100,"x":40,"z":112,"contract":0,"actors":[],"hits":[],"hunt":[]}');
CALL godogs_trade(1502,502,1,101,'worker-a',2,20002,36,1,0,1,0,0,'[0,0,0,0]',1,0,0,0,0,0,0,0,0,'',
'{"world":1,"life":1,"instant":20000101,"x":40,"z":112,"contract":2,"actors":[],"hits":[],"hunt":[]}');
SELECT 'registration',e.employer_id,e.created_ms,e.deadline_ms,s.guard_id,s.stage,s.last_ms FROM godogs_m5_escort e JOIN godogs_m5_slot s USING(contract_id) WHERE e.contract_id=2;
-- 空位暂停消息先在主场作出。护卫身份、待集合阶段和较新的登记时间均应保留。
CALL godogs_combat_accept(0,0,0,101,'worker-a',2,2000005099,-2,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'',
'{"world":1,"instant":20000050,"practice":[],"hunt":[],"actors":[],"escort":[{"id":2,"seat":1,"boss":501,"guard":0,"stage":0,"deadline":20300050,"grace":30000,"stable":0,"paused":1,"deferred":0,"eligible":0,"reason":""}]}',
'[[1,501],[3,2]]',1901);
SET @pause_seq=(SELECT seq FROM godogs_combat_inbox WHERE request_id=2000005099);
CALL godogs_combat_execute(@pause_seq);
SELECT 'seat_pause',contract_id,guard_id,stage,paused,deadline_ms,last_ms FROM godogs_m5_slot WHERE contract_id=2;
-- 雇主中途离开。未就绪名额退还雇主，不向在途护卫发放报酬。重复执行仍只有一笔。
CALL godogs_combat_accept(0,0,0,101,'worker-a',2,2000050099,-2,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'',
'{"world":1,"instant":20000500,"practice":[],"hunt":[],"actors":[],"escort":[{"id":2,"seat":1,"boss":501,"guard":0,"stage":7,"deadline":20300050,"grace":30000,"stable":0,"paused":1,"deferred":0,"eligible":0,"reason":"雇主离场，退还未履约名额"}]}',
'[[1,501],[3,2]]',1902);
SET @return_seq=(SELECT seq FROM godogs_combat_inbox WHERE request_id=2000050099);
CALL godogs_combat_execute(@return_seq);
CALL godogs_combat_execute(@return_seq);
SELECT 'seat_final',e.phase,s.guard_id,s.stage,s.paused,s.settled_ms FROM godogs_m5_escort e JOIN godogs_m5_slot s USING(contract_id) WHERE e.contract_id=2;
SELECT 'seat_cash',who_id,delta,reason FROM godogs_m5_cash WHERE contract_id=2 ORDER BY seq;
SELECT 'seat_balance',character_id,quantity FROM phase6_player.asset_balance WHERE character_id IN (501,502) AND asset_kind='CURRENCY' AND asset_id=1 ORDER BY character_id;
SELECT 'seat_ledger',character_id,COUNT(*),SUM(delta) FROM phase6_player.asset_ledger WHERE character_id IN (501,502) GROUP BY character_id;
SELECT 'seat_inbox',request_id,applied FROM godogs_combat_inbox WHERE request_id IN (2000005099,2000050099);
