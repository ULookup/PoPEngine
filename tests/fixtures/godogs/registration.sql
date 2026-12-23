-- 发布、重发、接取以及真实原号的就绪。提交慢不改变集合开始时刻。
CALL godogs_trade(1501,501,1,101,'worker-a',2,20001,35,1,0,1,0,0,'[0,0,0,0]',1,0,0,0,25,0,0,0,0,'',
'{"world":1,"life":1,"instant":20000000,"x":40,"z":112,"contract":0,"actors":[],"hits":[],"hunt":[]}');
CALL godogs_trade(1501,501,1,101,'worker-a',2,20001,35,1,0,1,0,0,'[0,0,0,0]',1,0,0,0,25,0,0,0,0,'',
'{"world":1,"life":1,"instant":20000100,"x":40,"z":112,"contract":0,"actors":[],"hits":[],"hunt":[]}');
CALL godogs_trade(1502,502,1,101,'worker-a',2,20002,36,1,0,1,0,0,'[0,0,0,0]',1,0,0,0,0,0,0,0,0,'',
'{"world":1,"life":1,"instant":20000101,"x":40,"z":112,"contract":2,"actors":[],"hits":[],"hunt":[]}');
SELECT 'registration',e.employer_id,e.created_ms,e.deadline_ms,s.guard_id,s.stage,s.last_ms FROM godogs_m5_escort e JOIN godogs_m5_slot s USING(contract_id) WHERE e.contract_id=2;
CALL godogs_combat_accept(1502,502,1,101,'worker-a',2,20003,37,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'就绪',
'{"world":1,"instant":20000200,"life":1,"practice":[],"hits":[],"hunt":[],"actors":[],"contract":2,"actual":1,"escort":[{"id":2,"seat":1,"boss":501,"guard":502,"stage":2,"deadline":20300000,"grace":30000,"stable":0,"paused":0,"deferred":0,"eligible":0,"reason":"已就绪"}]}',
'[[1,501],[1,502],[3,2]]',1801);
SET @ready_seq=(SELECT seq FROM godogs_combat_inbox WHERE request_id=20003);
CALL godogs_combat_execute(@ready_seq);
CALL godogs_combat_execute(@ready_seq);
CALL godogs_combat_order(502,20003);
SELECT 'ready',contract_id,guard_id,stage,last_ms FROM godogs_m5_slot WHERE contract_id=2;
CALL godogs_trade(1502,502,1,101,'worker-a',2,20003,37,0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'',
'{"world":1,"life":1,"instant":20000300,"x":40,"z":112,"contract":2,"actors":[],"hits":[],"hunt":[]}');
CALL godogs_trade(1501,501,1,101,'worker-a',2,20004,35,1,0,1,0,0,'[0,0,0,0]',1,0,0,0,25,0,0,0,0,'',
'{"life":1,"instant":20000300,"x":40,"z":112,"contract":0,"actors":[],"hits":[],"hunt":[]}');
SELECT 'registration charges',COUNT(*),SUM(delta) FROM phase6_player.asset_ledger WHERE character_id=501;
SELECT request_id,applied,actual_qty FROM godogs_m3_order WHERE request_id BETWEEN 20001 AND 20004;
