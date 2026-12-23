"""在独立 MySQL 容器复现交付、恢复及现场登记。仅 --delivery 发布本机临时端口。
从 Linux 主仓执行 python3 -B tests/godogs_combat_inbox.py。只验证真实事务，不推断联网时延。
"""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import json
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import uuid

from asset_fencing import require
from data_recovery import call, retry, stop_process

ROOT = Path(__file__).resolve().parents[1]
FIXTURE = ROOT / "tests" / "fixtures" / "godogs"


def install(run, reset=False):
    """只在新建的本轮容器中重新安装正式初始化脚本。"""
    if reset:
        run("DROP DATABASE pop_world; DROP DATABASE phase6_player;")
    run("CREATE DATABASE phase6_player; CREATE DATABASE pop_world; USE phase6_player;\n"
        "SOURCE storage/player.sql\nUSE pop_world;\n"
        "SOURCE storage/cluster.sql\nSOURCE storage/admission.sql\n")
    run((FIXTURE / "sample.sql").read_text())


def attack(who, rid, kind):
    """模拟正常的流月击杀事实，依赖只含本人和该兽，不包含远处护送双方。"""
    beast = 900001010 + kind
    practice = [dict(id=who, family=5, score=1)] if rid == 9091 else []
    subjects = [[1, who], [2, beast]] + ([[5, who]] if practice else [])
    facts = dict(world=1, instant=11111111 + rid, life=1, practice=practice, actors=[], hunt=[],
                 skill_root=9000, hits=[dict(victim=beast, vlife=1, kind=kind,
                                            damage=12, hp=0, vx=20, vz=66)])
    return (f"CALL godogs_combat_accept({who+1000},{who},1,101,'worker-a',2,{rid},50,"
            f"0,0,1,0,0,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,'上挑','{json.dumps(facts)}',"
            f"'{json.dumps(subjects)}',1001);")


def move(sql, who, home=False):
    """通过原角色交接过程变更写权。"""
    args = dict(transfer_id=f"shift-{who}-{int(home)}", character=who,
                holder="controller", candidate=1, source="worker-b" if home else "worker-a",
                target="worker-a" if home else "worker-b", epoch=2 if home else 1)
    return json.loads(sql(f"CALL phase6_player.pop_move_player('move','{json.dumps(args)}')"))


def wait_row(sql, table, minimum=1):
    """仅在独立容器观测正在等待的行锁，避免把线程调度时间当作 SQL 竞争。"""
    retry(f"等待实际的 {table} 行锁", lambda: sql(
        f"SELECT COUNT(*)>={minimum} FROM performance_schema.data_locks WHERE "
        f"OBJECT_NAME='{table}' AND LOCK_STATUS='WAITING'") == "1", timeout=2)


def slow_award(sql, client, env):
    """用命名锁明确控制首笔掉落，不使用固定休眠来猜测持锁时间。"""
    first = attack(501, 9091, 1)
    require(json.loads(sql(first))["outcome"] == 1, "未接收流月第一笔")
    require(json.loads(sql("CALL godogs_combat_take(0)"))["seq"] == 1, "首单未被领取")
    sql("CREATE TRIGGER delay_first BEFORE INSERT ON godogs_m5_relic FOR EACH ROW "
        "SET @held=IF(NEW.victim_id=900001011,GET_LOCK('first_drop',20),1)")
    lock = subprocess.Popen(client, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
    with ThreadPoolExecutor(max_workers=2) as pool:
        try:
            lock.stdin.write(b"SELECT GET_LOCK('first_drop',0);\n")
            lock.stdin.flush()
            retry("掉落锁生效", lambda: sql("SELECT IS_USED_LOCK('first_drop') IS NOT NULL") == "1",
                  timeout=5)
            pending = pool.submit(sql, "CALL godogs_combat_execute(1)")
            retry("首笔奖励进入等待", lambda: sql(
                "SELECT COUNT(*) FROM performance_schema.metadata_locks WHERE "
                "OBJECT_TYPE='USER LEVEL LOCK' AND LOCK_STATUS='PENDING'") == "1", timeout=5)
            leaving = pool.submit(move, sql, 501)
            wait_row(sql, "player_owner_guard")
            require(json.loads(sql(first))["seq"] == 1, "待处理时原单重发重复入队")
            require(json.loads(sql(attack(501, 9092, 2)))["seq"] == 2, "第二击无法受理")
            require(json.loads(sql(attack(502, 9093, 4)))["seq"] == 3, "独立角色无法受理")
            require(json.loads(sql("CALL godogs_combat_take(0)"))["seq"] == 3,
                    "同角色后单越序或无关角色被阻塞")
            sql("CALL godogs_combat_execute(3)")
            require(sql("CALL godogs_combat_pending(101,502,0,0)") == "0" and
                    sql("CALL godogs_combat_pending(101,501,0,0)") == "1" and not pending.done(),
                    "慢奖励期间角色隔离失败")
            print("首单执行在途，同角色下一击已受理，无关角色已结算")
            growth(sql)
            require(not pending.done(), "独立成长等到了掉落解锁")
        finally:
            stop_process(lock)
        require(json.loads(pending.result())["ok"] == 1, "解锁后首笔未完成")
        require(leaving.result()["state"] == "COMMITTED", "首笔执行后仍不能转属")
    sql("DROP TRIGGER delay_first")
    require(sql("SELECT score FROM godogs_combat_mastery WHERE character_id=501 AND family=5")
            == "9", "较晚落库的攻击回退了独立成长分数")
    print("首击在途时同角色独立成长已应用，旧攻击落库仍保留分数 9")
    require(json.loads(sql("CALL godogs_combat_take(0)"))["seq"] == 2, "同角色后单未放行")
    sql("CALL godogs_combat_execute(2)")
    require(move(sql, 501, home=True)["state"] == "COMMITTED", "持久订单完成后迁回失败")
    require(json.loads(sql("CALL godogs_combat_execute(1)"))["duplicate"] == 1 and
            sql("SELECT COUNT(*) FROM godogs_m5_relic") == "3", "重发重复掉落")


def recovery(sql):
    """核对离线赏金、两类旧归属、错号查单及世界事件重放。"""
    rows = sql((FIXTURE / "recover.sql").read_text()).splitlines()
    orders = [json.loads(line) for line in rows if line.startswith("{")]
    require(any(o.get("victim_hp") == 163 and o["damage"] == 17 for o in orders),
            "原单丢失精英受击血量")
    require("bounty receipts\t1\t300" in rows and "offline balance\t501\t400" in rows,
            "已接收赏金在换服后漏发或多发")
    require(sum(o.get("outcome") == 0 for o in orders) == 3, "错实例、动作或原号得到确认")
    require([(o["request_id"], o["outcome"]) for o in orders if o.get("outcome", 0) >= 3]
            == [(9097, 4), (9100, 3)], "角色与场景失权没有正确隔离")
    require({"next": 8, "through": 8, "rows": []} in orders and "900001011\t2\t60" in rows,
            "世界和成长记录未计入恢复上界，或重复生成怪物")
    require(sql("SELECT SUM(pending_count) FROM godogs_combat_capacity") == "0",
            "完成后未释放收件容量")
    print("离线赏金只支付 300 一次，重放只复生一次，角色转属及场景失权已区分")


def legacy(sql):
    """旧日志补入真实雇主和精英参与者。接管前后的代次分别核实。"""
    require(json.loads(sql("CALL godogs_scene_recover(101,'worker-a',2)"))["pending"] == 1,
            "首笔尚未落账却恢复了过时的现场")
    sql("CALL godogs_combat_execute(1)")
    rows = sql((FIXTURE / "legacy.sql").read_text()).splitlines()
    require([r.split("\t")[-1] for r in rows if r.startswith("legacy actors")]
            == ["501", "502", "503"], "旧日志误纳入无关护卫或缺少退款人")
    require("balance after guard death\t502\t220" in rows and
            "balance after bounty\t502\t520" in rows, "原合同退款或原委托奖励错误")
    require([json.loads(row)["ok"] for row in rows[-4:]] == [0, 1, 1, 0],
            "当前持有者或交接目标验证错误")
    print("旧护卫死亡只退真实雇主 20，旧精英只发 300，交接目标按代次恢复")


def registration(sql, client, env):
    """受击回执展示不会扩张资产依赖。重复登记只产生一次预存。"""
    sql("CALL godogs_combat_execute(1)")
    rows = sql((FIXTURE / "receipt.sql").read_text()).splitlines()
    require(len(json.loads(rows[-2])["hits"]) == 2 and rows[-1] == "1\t2" and
            len([line for line in rows if line.startswith("subjects")]) == 2,
            "普通受击参与了资产依赖或原单丢失")
    sql("UPDATE godogs_m3_vehicle SET owner_id=501,space_id=101,cargo_version=4,door_locked=1 "
        "WHERE vehicle_id=701; INSERT INTO godogs_m3_box(owner_id,cargo_id,loaded_version) "
        "VALUES(501,801,4); SET @box=LAST_INSERT_ID(); INSERT INTO godogs_m3_stock VALUES "
        "(501,@box,0,3),(501,@box,2,4);")
    lock = subprocess.Popen(client, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
    try:
        lock.stdin.write(b"USE pop_world;\nSTART TRANSACTION;\n"
                         b"UPDATE godogs_m3_vehicle SET door_locked=0,cargo_version=5 "
                         b"WHERE vehicle_id=701;\n"
                         b"UPDATE godogs_m3_mine SET remaining=0 WHERE space_id=101;\n"
                         b"SELECT GET_LOCK('truck_mine',0);\n")
        lock.stdin.flush()
        retry("车仓和矿点独占", lambda: sql(
            "SELECT IS_USED_LOCK('truck_mine') IS NOT NULL") == "1", timeout=5)
        rows = sql((FIXTURE / "registration.sql").read_text()).splitlines()
        require(sql("SELECT IS_USED_LOCK('truck_mine') IS NOT NULL") == "1",
                "登记期间车仓和矿点锁提前释放")
    finally:
        stop_process(lock)
    require("registration charges\t1\t-25" in rows and "ready\t2\t502\t2\t20000200" in rows,
            "登记重发重复预存或就绪未按现场时间应用")
    require("registration\t501\t20000000\t20300000\t502\t1\t20000101" in rows,
            "新合同或接单依赖 SQL 执行时间")
    views = [json.loads(r) for r in rows if r.startswith("{") and '"shop_tools"' in r]
    require(views[-1]["ok"] == 0 and ":w:" not in views[1]["scene_facts"],
            "旧 Worker 新写入未拒绝，或旧登记回执再次安装合同")
    require(views[0]["cargo_items"] == [3, 0, 4, 0] and views[0]["cargo_ore"] == 7 and
            views[2]["cargo_items"] == [0, 0, 0, 0] and views[2]["cargo_ore"] == 0 and
            all(v["cargo_version"] == 4 and v["locked"] and v["mine_left"] > 0 for v in views),
            "车仓版号、门锁与查看资格不一致，或读到未提交的矿点")
    print("混合攻击原单保留两条命中，护送登记预存一次，旧回包不重装合同")
    print("车辆和矿点独占时登记完成，锁车货物仅车主可见，未读到新版本未提交的解锁")


def bounty_race(sql, client, env):
    """同场首轮没有委托行。第二人应在公开精英位等待，随后只能读到已接单。"""
    sql("CALL godogs_combat_execute(1)")
    sql("UPDATE godogs_beast SET hp=0 WHERE space_id=101 AND kind=3; "
        "CREATE TRIGGER delay_bounty BEFORE INSERT ON godogs_bounty FOR EACH ROW "
        "SET @held=GET_LOCK('first_bounty',20)")
    facts = json.dumps(dict(world=1, life=1, instant=20001000, x=40, z=112,
                            contract=0, actors=[], hits=[], hunt=[]))

    def register(who):
        """两名角色提交同一现场的合法登记。"""
        return json.loads(sql(
            f"CALL godogs_trade({who+1000},{who},1,101,'worker-a',2,{who+21000},48,"
            "1,0,1,0,0,'[0,0,0,0]',1,0,0,0,0,0,0,0,0,'',"
            f"'{facts}')"))

    lock = subprocess.Popen(client, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
    with ThreadPoolExecutor(max_workers=2) as pool:
        try:
            lock.stdin.write(b"SELECT GET_LOCK('first_bounty',0);\n")
            lock.stdin.flush()
            retry("首轮登记锁生效", lambda: sql(
                "SELECT IS_USED_LOCK('first_bounty') IS NOT NULL") == "1", timeout=5)
            first = pool.submit(register, 501)
            retry("第一人进入登记", lambda: sql(
                "SELECT COUNT(*) FROM performance_schema.metadata_locks WHERE "
                "OBJECT_TYPE='USER LEVEL LOCK' AND LOCK_STATUS='PENDING'") == "1", timeout=5)
            second = pool.submit(register, 502)
            wait_row(sql, "godogs_beast")
        finally:
            stop_process(lock)
        require(first.result()["ok"] == 1 and second.result()["ok"] == 0 and
                sql("SELECT hunter FROM godogs_bounty WHERE space_id=101") == "501",
                "同场首轮重复登记")
    print("首轮同场竞接只授予第一人，第二人等待的是同一公开精英位")


def growth(sql):
    """首单掉落正在等待，独立成长应能先更新同一角色的熟练度行。"""
    record = json.loads(sql((FIXTURE / "growth.sql").read_text()))
    claim = json.loads(sql("CALL godogs_combat_take(1)"))
    require(record["seq"] == claim["seq"] == 4 and claim["op"] == -3,
            "独立成长没有交给成长执行器")
    sql("CALL godogs_combat_execute(4)")
    require(sql("SELECT score,last_ms FROM godogs_combat_mastery WHERE character_id=501 "
                "AND family=5") == "9\t11145911" and
            sql("SELECT pending_count FROM godogs_combat_capacity WHERE space_id=101 AND growth")
            == "0", "独立成长尚未结算或容量未归还")


def handover(sql, client, env):
    """两种并发顺序下验证归属快照。转属先完成时，先前开始但尚未接管的命令必须被隔离。"""
    sql("CALL godogs_combat_execute(1)")
    for recording in (True, False):
        table = "godogs_combat_inbox" if recording else "phase6_player.player_transfer"
        trigger = "hold_accept" if recording else "phase6_player.hold_transfer"
        sql(f"CREATE TRIGGER {trigger} BEFORE INSERT ON {table} FOR EACH ROW "
            "SET @held=GET_LOCK('in_progress',20)")
        lock = subprocess.Popen(client, stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
        with ThreadPoolExecutor(max_workers=3) as pool:
            try:
                lock.stdin.write(b"SELECT GET_LOCK('in_progress',0);\n")
                lock.stdin.flush()
                retry("交接锁已生效", lambda: sql(
                    "SELECT IS_USED_LOCK('in_progress') IS NOT NULL") == "1", timeout=5)
                if recording:
                    accepted = pool.submit(sql, attack(501, 9221, 2))
                else:
                    moved = pool.submit(move, sql, 502)
                retry("先到操作已持锁", lambda: sql(
                    "SELECT COUNT(*) FROM performance_schema.metadata_locks WHERE "
                    "OBJECT_TYPE='USER LEVEL LOCK' AND LOCK_STATUS='PENDING'") == "1", timeout=5)
                if recording:
                    moved = pool.submit(move, sql, 501)
                else:
                    accepted = pool.submit(sql, attack(502, 9222, 4))
                wait_row(sql, "player_character")
                if recording:
                    # 首单尚未提交，重发初查原号为空，随后排在独占交接之后。
                    duplicate = pool.submit(sql, attack(501, 9221, 2))
                    wait_row(sql, "player_character", minimum=2)
            finally:
                stop_process(lock)
            record = json.loads(accepted.result())
            if recording:
                require(json.loads(duplicate.result()) == record,
                        "原号重发等待转属后没有认出已受理的原单")
            require(moved.result()["state"] == "COMMITTED" and
                    record["outcome"] == (1 if recording else 4), "转属与收件先后关系错误")
        sql(f"DROP TRIGGER {trigger}")
    sql("CALL godogs_combat_execute(2)")
    require(sql("SELECT request_id FROM godogs_m3_order WHERE request_id IN (9221,9222)") ==
            "9221", "交接前已接收原单丢失或后到的请求被错误执行")
    print("先收件可跨转属重发并结算，先转属则等待者看到新归属并拒收")


def restore_slots(sql):
    """新场初始化，旧场补缺，活动合同及委托只恢复相关死亡名单。"""
    sql("CALL godogs_combat_execute(1)")
    rows = sql((FIXTURE / "world-recover.sql").read_text()).splitlines()
    empty, partial, downed = (json.loads(row) for row in rows)
    slots = {b["kind"]: b for b in empty["animals"]}
    repaired = {b["kind"]: b for b in partial["animals"]}
    require(set(slots) == set(repaired) == {1, 2, 3, 4} and slots[4]["next_ms"] > 0 and
            slots[4] == repaired[4] and repaired[2]["life_id"] == 6 and
            repaired[2]["hp"] == 0 and repaired[2]["next_ms"] == 12345 and
            sorted(downed["downed"]) == [501, 502, 503], "补兽位覆盖旧代次或恢复无关人员")
    print("恢复四个兽位不重抽既有时刻，死亡清单只包含相关三人")


def departed(sql):
    """已接收原单可查。明确离场或已跨场的同会话旧指令不得在日后突然生效。"""
    sql("CALL godogs_combat_execute(1)")
    sql("UPDATE admission_seat SET state='LEFT',has_avatar=0 WHERE character_id=501;"
        "UPDATE phase6_player.player_character SET has_session=0 WHERE character_id=501;")
    require(json.loads(sql(attack(501, 9091, 1)))["outcome"] == 2 and
            json.loads(sql(attack(501, 9092, 2)))["outcome"] == 4,
            "离场影响已接收原单，或离场后没有隔离未受理的旧攻击")
    sql("UPDATE admission_seat SET space_id=102 WHERE character_id=502")
    require(json.loads(sql(attack(502, 9093, 4)))["outcome"] == 4,
            "已换场的角色仍可重放旧场攻击")
    print("已离场或已换场的旧指令拒收，既有原单仍可按原号确认")


def seat(sql):
    """主场仍按空位发出暂停及退款时，数据库已受理在途护卫登记。"""
    sql("CALL godogs_combat_execute(1)")
    rows = sql((FIXTURE / "seat.sql").read_text()).splitlines()
    require("seat_pause\t2\t502\t1\t1\t20300050\t20000101" in rows and
            "seat_final\t3\t502\t7\t0\t20000500" in rows,
            "旧的空位变化覆盖了已接单护卫或回退登记时间")
    cash = [r.split("\t")[1:3] for r in rows if r.startswith("seat_cash")]
    require(cash == [["501", "-25"], ["501", "25"], ["502", "0"]] and
            "seat_balance\t501\t100" in rows and
            "seat_balance\t502\t200" in rows and
            [r for r in rows if r.startswith("seat_ledger")] == ["seat_ledger\t501\t2\t0"],
            "在途名额退款或重复执行改变余额")
    require(sum(r.startswith("seat_inbox") and r.endswith("\t1") for r in rows) == 2,
            "暂停或离场未提交")
    print("在途护卫身份和登记时间保留，离场只退雇主 25 一次，护卫收到零额账单")


def simultaneous(sql, first):
    """最后一发互杀。只在本轮独立数据库中阻断第二份遗物，验证整组回滚与原单恢复。"""
    second = 1003 - first
    sql("UPDATE godogs_m3_bag SET active_slot=1 WHERE character_id IN (501,502);"
        "INSERT INTO godogs_m3_tool(tool_id,owner_id,kind,slot_no,durability,max_durability,loaded)"
        " VALUES(8501,501,7,1,1,1,1),(8502,502,7,1,1,1,1);"
        "INSERT INTO phase6_player.asset_balance VALUES (501,'ITEM',3109,1),(502,'ITEM',3109,1)")
    instant = 1777712345678

    def shot(who):
        """采用 GameWorker 生成的死亡事实格式，现场生命为 10。"""
        return dict(world=1, instant=instant, life=1, loaded_before=1, practice=[], actors=[],
                    hunt=[], hits=[dict(victim=1003-who, vlife=1, kind=0, damage=10,
                                        hp=0, actual_hp=0, result=1, vx=20, vz=66)])

    def accept(shooter, companion):
        """首条原单和其他相关成员使用同一个收件事务。"""
        facts = shot(shooter)
        if companion:
            facts["peers"] = [dict(acct=1000+companion, who=companion, sess=1, rid=9000+companion,
                op=42, qty=0, quoted=0, tool=8000+companion, slot=1, choices=[0]*4, reason="射击",
                intent=dict(site=0, box=0, ver=0, kind=0, ask=0, cargo=0, owner=0, cargo_ver=0,
                            placement=0, life=1, contract=0, remains=0), facts=shot(companion))]
        return (f"CALL godogs_combat_accept({1000+shooter},{shooter},1,101,'worker-a',2,"
                f"{9000+shooter},42,0,0,1,{8000+shooter},1,'[0,0,0,0]',0,0,0,0,0,0,0,0,0,"
                f"'射击','{json.dumps(facts, ensure_ascii=False)}','[[1,501],[1,502]]',1001)")

    command = accept(first, second)
    result = json.loads(sql(command))
    require(result["outcome"] == 1 and json.loads(sql(command)) == result, "互杀重发重复受理")
    seq = result["seq"]
    for who in (first, second):
        pending = json.loads(sql(f"CALL godogs_combat_order({who},{9000+who})"))
        status = json.loads(sql(f"CALL godogs_combat_status('worker-a',101,{who},{9000+who},42)"))
        require(pending["pending"] == 1 and status["seq"] == seq and status["outcome"] == 1,
                "组内原单未关联到同一笔待执行收件")

    def refuse_separate_member():
        try:
            sql(accept(second, None))
        except Exception as error:
            require("Combat journal request conflict" in str(error), str(error))
        else:
            raise RuntimeError("组内成员仍能单独重送")

    refuse_separate_member()
    page1 = json.loads(sql("CALL godogs_combat_recorded(0,0,1)"))
    page2 = json.loads(sql(f"CALL godogs_combat_recorded(0,{page1['next']},1)"))
    require(sorted((r["who"], r["rid"]) for r in page1["rows"]+page2["rows"])
            == [(501, 9501), (502, 9502)] and page1["through"] == page2["through"] == seq,
            "成员分页跨过了组内原单")
    sql("DELIMITER //\nCREATE TRIGGER stop_second_relic BEFORE INSERT ON godogs_m5_relic FOR EACH ROW "
        f"BEGIN IF NEW.victim_id={first} THEN SIGNAL SQLSTATE '45000' "
        "SET MESSAGE_TEXT='second relic paused'; END IF; END//\nDELIMITER ;")
    try:
        sql(f"CALL godogs_combat_execute({seq})")
    except Exception as error:
        require("second relic paused" in str(error), str(error))
    else:
        raise RuntimeError("第二份遗物故障未触发")
    finally:
        sql("DROP TRIGGER stop_second_relic")
    require(sql("SELECT (SELECT SUM(loaded) FROM godogs_m3_tool),"
                "(SELECT COUNT(*) FROM godogs_m5_relic),(SELECT COUNT(*) FROM godogs_m3_order),"
                "(SELECT COUNT(*) FROM phase6_player.asset_ledger),"
                "(SELECT COUNT(*) FROM godogs_m5_life WHERE hp=0)") == "2\t0\t0\t0\t0",
            "第二份遗物失败时第一笔扣弹、死亡或原单未回滚")
    require(json.loads(sql("CALL godogs_scene_recover(101,'worker-a',2)"))["pending"] == 1,
            "恢复放行了未完成的互杀")
    require(json.loads(sql("CALL godogs_combat_take(0)"))["seq"] == seq,
            "重启后的执行器没有领到待处理互杀")
    require(json.loads(sql(f"CALL godogs_combat_execute({seq})"))["duplicate"] == 0 and
            json.loads(sql(f"CALL godogs_combat_execute({seq})"))["duplicate"] == 1 and
            json.loads(sql(command))["outcome"] == 2, "重复执行没有识别已完成整组")
    refuse_separate_member()
    require(json.loads(sql("CALL godogs_scene_recover(101,'worker-a',2)"))["pending"] == 0,
            "互杀已完成，场景仍无法恢复")
    for who in (first, second):
        other = 1003-who
        order = json.loads(sql(f"CALL godogs_combat_order({who},{9000+who})"))
        status = json.loads(sql(f"CALL godogs_combat_status('worker-a',101,{who},{9000+who},42)"))
        require(status["outcome"] == 2 and status["seq"] == seq and order["victim_id"] == other
                and order["victim_life"] == 1 and order["victim_hp"] == 0 and order["damage"] == 10,
                f"{who} 原号未恢复本人的命中结果")
        require(sql("SELECT COUNT(*) FROM godogs_m5_life l JOIN godogs_m5_relic r "
                    "ON l.character_id=r.victim_id AND l.life_id=r.life_id "
                    "JOIN godogs_m3_tool t ON t.relic_id=r.relic_id AND t.owner_id=l.character_id "
                    f"WHERE l.character_id={who} AND l.hp=0 AND l.last_attacker={other} "
                    f"AND r.attacker_id={other} AND t.loaded=0 AND t.tool_id={8000+who}") == "1",
                f"{who} 死亡代次、遗物和弹仓不一致")
        require(sql("SELECT COUNT(*),SUM(delta),SUM(quantity_after) FROM phase6_player.asset_ledger "
                    f"WHERE character_id={who} AND asset_id=3109") == "1\t-1\t0",
                f"{who} 未恰好扣除最后一发")
    print(f"{first}→{second} 收件 {seq}，成员分页与双向原号可查，第二份遗物故障整组回滚，"
          "恢复重领及重发后 501、502 各死亡一次、各扣弹一次、遗物各一把空枪")


def delivery(sql, directory, client_env, container, executable):
    """在独立目录和本机端口运行真实交付器。没有网络凭据输出。"""
    cert = directory / "cert.pem"
    key = directory / "key.pem"
    call(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
          "-subj", "/CN=delivery.test", "-addext", "subjectAltName=DNS:delivery.test",
          "-keyout", str(key), "-out", str(cert)])
    port = call(["docker", "port", container, "3306/tcp"]).stdout.strip()
    require(port.startswith("127.0.0.1:"), "本次临时数据库未限定为本机端口")
    journal = directory / "combat"
    env = dict(os.environ, GODOGS_COMBAT_DIR=str(journal),
               POP_PLAYER_MYSQL_HOST="127.0.0.1", POP_PLAYER_MYSQL_PORT=port.split(":")[1],
               POP_PLAYER_MYSQL_DATABASE="phase6_player", POP_PLAYER_MYSQL_USER="root",
               POP_PLAYER_MYSQL_PASSWORD=client_env["MYSQL_ROOT_PASSWORD"], POP_PLAYER_MYSQL_CA="",
               POP_PLAYER_MYSQL_GROUP_REPLICATION="0")
    for name in ("GODOGS_PLATFORM_TIMES", "GODOGS_COMBAT_TRACE"):
        env.pop(name, None)
    sql("UPDATE godogs_m3_bag SET active_slot=1 WHERE character_id IN (501,502,503);"
        "INSERT INTO godogs_m3_tool(tool_id,owner_id,kind,slot_no,durability,max_durability,loaded) "
        "SELECT 8000+character_id,character_id,7,1,1,1,1 FROM godogs_m3_bag "
        "WHERE character_id IN (501,502,503);"
        "INSERT INTO phase6_player.asset_balance VALUES "
        "(501,'ITEM',3109,1),(502,'ITEM',3109,1),(503,'ITEM',3109,1);"
        "CREATE TRIGGER hold_delivery BEFORE INSERT ON godogs_combat_inbox FOR EACH ROW "
        "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Combat inbox full'")

    def drive(phase):
        """每次重启重新选两个未占用的本地端口。"""
        with socket.socket() as first, socket.socket() as second:
            first.bind(("127.0.0.1", 0))
            second.bind(("127.0.0.1", 0))
            ports = [str(s.getsockname()[1]) for s in (first, second)]
        run = subprocess.run([str(executable), phase, str(directory), *ports],
                             env=env, capture_output=True, text=True, timeout=40)
        require(run.returncode == 0, run.stdout + run.stderr)
        print(run.stdout.strip())

    drive("publish")
    wal = journal / "1.wal"
    require(wal.is_file() and sql("SELECT COUNT(*) FROM godogs_combat_inbox") == "0",
            "日志未保留或阻断收件未生效")
    copy = directory / "record"
    shutil.copyfile(wal, copy)
    sql("DROP TRIGGER hold_delivery")
    drive("recover")
    require(not wal.exists(), "收件完成但本地日志仍在重放队列")
    shutil.copyfile(copy, wal)
    drive("replay")
    require(not wal.exists(), "原日志重复执行后没有回收")
    drive("cold")
    require(sql("SELECT COUNT(*),SUM(applied) FROM godogs_combat_inbox") == "2\t2" and
            sql("SELECT COUNT(*),COUNT(DISTINCT seq) FROM godogs_combat_member") == "3\t2",
            "两个独立决定没有收到同一组号下的全部原单")
    rows = sql("SELECT l.character_id,l.hp,t.loaded,COALESCE(r.victim_id,0),"
               "COALESCE(r.attacker_id,0),a.delta,a.quantity_after "
               "FROM godogs_m5_life l JOIN godogs_m3_tool t ON t.owner_id=l.character_id "
               "LEFT JOIN godogs_m5_relic r ON t.relic_id=r.relic_id AND r.life_id=l.life_id "
               "JOIN phase6_player.asset_ledger a ON a.character_id=l.character_id AND a.asset_id=3109 "
               "ORDER BY l.character_id").splitlines()
    require(rows == ["501\t0\t0\t501\t502\t-1\t0", "502\t0\t0\t502\t501\t-1\t0",
                     "503\t100\t0\t0\t0\t-1\t0"], f"场景交付后资产不一致 {rows}")
    print("实际 WAL 重放、重复重放和无本地日志冷查均通过，按角色、生命、弹仓、"
          "遗物原主、击杀者、扣弹、余弹列出实测值")
    print("\n".join(rows))
    sql("INSERT INTO godogs_bounty(space_id,hunter,hunter_life,beast_life,stage,deadline_ms,note) "
        "VALUES(101,503,1,1,2,1777712450000,'本次精英委托');"
        "UPDATE godogs_m3_tool SET slot_no=NULL WHERE owner_id=503;"
        "INSERT INTO godogs_m3_tool(tool_id,owner_id,kind,slot_no,durability,max_durability) "
        "VALUES(9503,503,5,1,1,1)")
    drive("elite")
    drive("root")
    require(sql("SELECT COUNT(*),COUNT(DISTINCT seq) FROM godogs_combat_member "
                "WHERE request_id IN (9954,177771235000099)") == "2\t1",
            "精英攻击和接单人的下压没有共同受理")
    require(sql("SELECT COUNT(*),SUM(delta) FROM phase6_player.asset_ledger "
                "WHERE character_id=503 AND asset_kind='CURRENCY' AND effect_kind='REWARD'")
            == "1\t300" and sql("SELECT COUNT(*) FROM godogs_m5_relic "
                "WHERE victim_id IN (503,900001013) AND life_id=1") == "2",
            "接单人和精英同步阵亡时未恰好支付一次赏金或缺少遗物")
    print("503 与精英同步阵亡，双方各有一份遗物，接单人获得 300 赏金一次")


def main():
    """只装载本次临时目录中的 SQL，退出后回收独立数据库。"""
    name = "godogs-combat-" + uuid.uuid4().hex[:12]
    env = dict(os.environ, MYSQL_ROOT_PASSWORD=secrets.token_hex(24))
    env["MYSQL_PWD"] = env["MYSQL_ROOT_PASSWORD"]
    driver = Path(sys.argv[2]).resolve() if len(sys.argv) == 3 and sys.argv[1] == "--delivery" else None
    if driver:
        require(driver.is_file(), "缺少本轮交付测试程序")
        source = os.environ.get("GODOGS_DUEL_DIR")
        require(source and all((Path(source) / f"{role}.{part}").is_file()
                               for role in [501, 502] for part in ["intent", "result"]),
                "请设置 GODOGS_DUEL_DIR，并先运行 godogs_timeline 导出本次同刻决定")
    network = ["-p", "127.0.0.1::3306"] if driver else ["--network", "none"]
    with ExitStack() as stack:
        stage = Path(stack.enter_context(tempfile.TemporaryDirectory())) / "storage"
        shutil.copytree(ROOT / "storage", stage, ignore=shutil.ignore_patterns("*.cc", "*.h"))
        shutil.copytree(ROOT / "games/godogs/storage", stage, dirs_exist_ok=True)
        call(["docker", "run", "--pull=never", "-d", "--name", name, *network,
              "--mount", f"type=bind,src={stage},dst=/test/storage,ro",
              "--tmpfs", "/var/lib/mysql:rw,size=512m", "-e", "MYSQL_ROOT_PASSWORD",
              "mysql:8.0.44", "--transaction-isolation=READ-COMMITTED",
              "--innodb-lock-wait-timeout=3", "--innodb-buffer-pool-size=64M"], env=env)
        stack.callback(call, ["docker", "rm", "-fv", name])
        client = ["docker", "exec", "-i", "-w", "/test", "-e", "MYSQL_PWD", name,
                  "mysql", "--protocol=TCP", "-h127.0.0.1", "-uroot", "-B", "-r", "-N"]
        retry("独立 MySQL 上线", lambda: call(client, env=env, data="SELECT 1",
              check=False).stdout.strip() == "1", timeout=90)

        def run(statement):
            """使用容器本地回环地址调用正式过程，操作失败时只输出数据库错误。"""
            answer = call(client, env=env, data=statement, check=False)
            require(not answer.returncode and "ERROR " not in answer.stderr, answer.stderr)
            return answer.stdout.strip()

        def sql(statement):
            return run("USE pop_world;\n" + statement)

        install(run)
        if driver:
            delivery(sql, stage.parent, env, name, driver)
            return
        if sys.argv[1:] == ["--group"]:
            simultaneous(sql, 501)
            install(run, reset=True)
            simultaneous(sql, 502)
            return
        slow_award(sql, client, env)
        recovery(sql)
        for check in (legacy, registration, departed, seat, bounty_race, handover, restore_slots):
            install(run, reset=True)
            sql(attack(501, 9091, 1))
            if check in (registration, bounty_race, handover):
                check(sql, client, env)
            else:
                check(sql)


if __name__ == "__main__":
    main()
