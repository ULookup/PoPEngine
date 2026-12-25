"""在带资产和动态成员的场景中制造检查点之后的进程故障，通过正式网关观察接管。"""

from contextlib import ExitStack
import json
import os
from pathlib import Path
import signal
import subprocess

from asset_client import asset
from combat_client import action
from data_recovery import retry
from realtime_integration import SPACE, require


def check_recovery(client, ports, issue, sql, ctl, source, target, root, build, port, manager, stop_home):
    """只重连第一名角色，核对离线队友、原消费和继续行动所需的全量基线。"""
    def control(*args):
        result = subprocess.run([*ctl, *map(str, args)], check=True,
                                capture_output=True, text=True, timeout=35)
        return json.loads(result.stdout)

    sql("USE phase6_player; INSERT INTO asset_product VALUES (7,1,7,51,2,TRUE);"
        "INSERT INTO asset_balance VALUES(501,'CURRENCY',1,50)")
    with ExitStack() as stack:
        first = stack.enter_context(client(ports[0]))
        require(first.bind(issue(11)) == "SESSION_READY", "第一位角色认证失败")
        require(first.enter(501, 21)["status"] == "SESSION_READY", "角色未入场")
        first.sample(21)
        first.confirm(22)
        original = control("owner", SPACE)["instance"]
        for destination, xid in ((target, "live-away"), (original, "live-return")):
            planned = control("move", SPACE, destination, xid)
            require(planned["state"] == "ACTIVATED" and planned["evidence"]["kind"] == "frozen",
                    f"带角色的在线整场交接未取得源冻结确认 {planned}")
        require(first.move(1, "x")["status"] in ("STALE_ROUTE", "STALE"),
                "旧承载代次仍可移动角色")
        first = stack.enter_context(client(ports[0]))
        require(first.bind(issue(11)) == "SESSION_READY" and
                first.enter(501, 25, reconnect=True)["status"] == "SESSION_READY", "计划搬迁后未能重连")
        first.sample(25)
        first.confirm(26)
        control("checkpoint", SPACE)
        # 确保故障点之前的最后一次成功保存早于第二个席位提交。
        sql("DELIMITER //\nCREATE TRIGGER hold_snapshot BEFORE UPDATE ON space_guard "
            "FOR EACH ROW BEGIN IF NEW.checkpoint_tick<>OLD.checkpoint_tick THEN "
            "SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='test checkpoint unavailable'; "
            "END IF; END//\nDELIMITER ;")
        saved = int(sql(f"SELECT checkpoint_tick FROM space_guard WHERE space_id={SPACE}"))
        second = stack.enter_context(client(ports[0]))
        require(second.bind(issue(12)) == "SESSION_READY", "第二位角色认证失败")
        entered = second.enter(502, 31)
        require(entered["status"] == "SESSION_READY" and int(entered["server_tick"]) > saved,
                f"成员没有在检查点之后完成入场 {entered}")
        second.sample(31)
        second.confirm(32)
        purchase = asset(first, "PURCHASE", 701, 7, 2)
        require(purchase["status"] == "ASSET_COMMITTED", "检查点之后的购买未提交")
        children = Path(f"/proc/{source.child.pid}/task/{source.child.pid}/children")
        victim, = [int(pid) for pid in children.read_text().split()
                   if Path(f"/proc/{pid}/comm").read_text().strip() == "game_worker"]
        os.kill(victim, signal.SIGKILL)
        source.line("event=worker_exit_proven")
        sql("DROP TRIGGER hold_snapshot")
        move = control("move", SPACE, target, "session-recovery")
        require(move["state"] == "ACTIVATED" and move["tick"] == saved and
                move["new_epoch"] == planned["new_epoch"] + 1 and move == control("transfer", "session-recovery"),
                f"接管结果和持久查询不一致 {move}")
        fresh = stack.enter_context(client(ports[1]))
        require(fresh.bind(issue(11)) == "SESSION_READY", "接管后认证失败")
        restored = fresh.enter(501, 41, reconnect=True)
        require(restored["status"] == "SESSION_READY", f"接管后无法重连 {restored}")
        baseline = fresh.sample(41)
        require(any(int(row["entity_id"]) == 502 and row["kind"] == "BLOCK_BASELINE"
                    for row in baseline), f"接管后丢失尚未重连的队友 {baseline}")
        fresh.confirm(42)
        require(fresh.move(1, "x")["status"] == "APPLIED", "新承载未采纳移动")
        require(asset(fresh, "PURCHASE_QUERY", 701) == purchase and
                asset(fresh, "PURCHASE", 701, 7, 2) == purchase,
                "重连接管后已提交的购买结果发生变化")
        control("checkpoint", SPACE)
        cleaned = control("clean", "session-recovery")
        require(cleaned["state"] == "CLEANED" and cleaned == control("transfer", "session-recovery"),
                "源退出且后继保存后未能按原号查询清理终态")
        prior = sql("SELECT owner_instance_id FROM phase6_player.player_owner_guard WHERE character_id=501")
        switched = control("move-player", 501, prior, 1, target, "player-501")
        require(switched["new_epoch"] == 2 and switched["target"] == target and
                switched == control("player-transfer", 501, "player-501") and
                switched == control("move-player", 501, prior, 1, target, "player-501"),
                f"角色持有者没有按原交接号持久提交 {switched}")
        require(asset(fresh, "PURCHASE_QUERY", 701) == purchase,
                "原物理连接未能在新 Player 查询原交易")
        require(asset(fresh, "PURCHASE", 702, 7, 1)["status"] == "ASSET_COMMITTED" and
                sql("SELECT asset_version FROM phase6_player.player_owner_guard WHERE character_id=501") == "2",
                "新 Player 未能继续结算第二笔交易")
        print(f"接管恢复 Tick={saved}，离线队友 502 可见，购买 701 仍为原交易", flush=True)

        def map_call(kind, body, cert="map-game"):
            response = subprocess.run([build / "map_authority_driver", f"127.0.0.1:{port}",
                    root / "ca.crt", root / (cert + ".crt"), root / (cert + ".key"), kind],
                    input=body, capture_output=True, text=True, check=True, timeout=7)
            return response.stdout.strip()

        def await_map(xid, state):
            try:
                return retry("持久换图阶段 " + state, lambda: map_call("query",
                             f'transfer_id:"{xid}"').startswith(state + " "), timeout=25)
            except Exception as error:
                raise AssertionError(list(manager.lines)[-24:]) from error

        # 先验证未授权角色不能以换图绕过游戏准入，再使用独立的游戏证书授权。
        release = control("release", SPACE + 1, "combat-next", "map-rules-71")
        require(release["config"] == 71 and release == control("release", SPACE + 1, "combat-next", "map-rules-71")
                and sql(f"SELECT COUNT(*) FROM space_release WHERE space_id={SPACE}") == "0",
                "发布号重试或单场规则隔离错误")
        fields = f"character:501 source_space:{SPACE} target_space:{SPACE+1} avatar_owner_epoch:1"
        require(map_call("request", 'transfer_id:"denied" ' + fields, "worker") == "7",
                "非游戏证书获得换图权限")
        map_call("request", 'transfer_id:"no-grant" ' + fields)
        await_map("no-grant", "CANCELLED")
        sql(f"INSERT INTO admission_grant VALUES({SPACE+1},501)")
        sql(f"INSERT INTO admission_match_seat(match_id,character_id,space_id,state) VALUES "
            f"(88,801,{SPACE+1},'HELD'),(88,802,{SPACE+1},'HELD')")
        map_call("request", 'transfer_id:"full-map" ' + fields)
        await_map("full-map", "CANCELLED")
        sql("UPDATE admission_match_seat SET state='RELEASED' WHERE match_id=88")
        ally = stack.enter_context(client(ports[0]))
        require(ally.bind(issue(12)) == "SESSION_READY", "队友认证失败")
        require(ally.enter(502, 51, reconnect=True)["status"] == "SESSION_READY", "队友未能重连")
        ally.sample(51)
        ally.confirm(52)
        require(action(ally, 90, 1, restored)["status"] == "APPLIED", "源图扣血未提交")
        require(action(fresh, 91, 2)["status"] == "APPLIED", "源图动作未提交")
        fields += ' operator_id:"gm-17" audit_reason:"restore-party-position"'
        map_call("request", 'transfer_id:"game-move" ' + fields)
        await_map("game-move", "ACTIVATED")
        require(sql("SELECT CONCAT(operator_id,'/',audit_reason) FROM avatar_transfer WHERE transfer_id='game-move'")
                == "gm-17/restore-party-position", "正式换图记录缺少游戏服务确认的操作者和原因")
        require(map_call("request", 'transfer_id:"game-move" ' + fields) == f"ACTIVATED {SPACE+1} 2",
                "重复游戏请求改变了原归属")
        require(map_call("request", 'transfer_id:"game-move" ' + fields.replace("character:501", "character:502")) == "6",
                "同一换图申请号可以更换角色")
        require(fresh.move(2, "x")["status"] == "STALE", "旧图仍能移动角色")
        require(ally.move(1, "x")["status"] == "APPLIED", "同场队友随换图者一起被冻结")
        arrival = stack.enter_context(client(ports[1]))
        require(arrival.bind(issue(11)) == "SESSION_READY", "目标角色认证失败")
        result = arrival.enter(501, 61, reconnect=True, space=SPACE+1)
        require(result["status"] == "SESSION_READY", f"目标换图重连失败 {result}")
        rows = arrival.sample(61)
        self_pose = next(row for row in rows if row["entity_id"] == "501")
        require(int(self_pose["health"]) == 90 and int(self_pose["resource"]) == 100,
                f"游戏选择的生命值或目标场默认资源不符 {self_pose}")
        arrival.confirm(62)
        require(action(arrival, 91, 2, original=fresh)["status"] == "STALE", "旧图动作在新图重新执行")
        require(control("evacuate-players", prior, target)["moved"] == 1 and
                control("evacuate-players", prior, target)["moved"] == 0,
                "滚动排空没有交出剩余角色或重复迁移")
        stop_home()
        require(asset(arrival, "PURCHASE_QUERY", 701) == purchase, "原 Player 退出后无法查询目标角色资产")
        print("游戏服务批准换图，旧图指令失效，重连后生命保留 90、资源重置 100", flush=True)
