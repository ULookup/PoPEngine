"""使用隔离的角色与世界主库、RabbitMQ 和两个真实网关验证购买、奖励及道具。"""

from contextlib import contextmanager
import json
import multiprocessing
import os
from pathlib import Path
import socket
import subprocess
from unittest.mock import patch

from combat_client import action, samples
from data_recovery import retry
from network_fixture import connect
from realtime_integration import Protocol, SPACE, require

ROOT = Path(__file__).resolve().parents[1]


@contextmanager
def asset_dependencies(sql):
    """资产域使用同一测试的角色分片与世界分片，消息仅发送到本轮独立 Broker。"""
    compose = ["docker", "compose", "-p", os.environ["POP_WORLD"] + "-cache",
               "-f", str(ROOT / "deploy/compose.data.yaml")]
    sql("USE phase6_player;\nSOURCE storage/assets.sql\nUSE pop_world;\nSOURCE storage/settlement.sql\n")
    subprocess.run([*compose, "up", "-d", "rabbitmq"], capture_output=True, check=True, timeout=90)
    container = subprocess.check_output([*compose, "ps", "-q", "rabbitmq"], text=True).strip()
    network = subprocess.check_output(["docker", "inspect", "-f", "{{json .NetworkSettings.Networks}}",
                                       container], text=True)
    address = next(iter(json.loads(network).values()))["IPAddress"]

    def ready():
        """验证 Worker 使用的 AMQP 地址已能响应协议协商。"""
        try:
            with socket.create_connection((address, 5672), timeout=1) as probe:
                probe.sendall(b"AMQP\x00\x00\x09\x01")
                return probe.recv(1) == b"\x01"
        except OSError:
            return False

    @contextmanager
    def outage():
        """在已受理的世界事件与投递之间停止 Broker，恢复后保持原队列数据。"""
        subprocess.run(["docker", "stop", "-t", "5", container], check=True, capture_output=True)
        try:
            yield
        finally:
            subprocess.run(["docker", "start", container], check=True, capture_output=True)
            retry("Broker 恢复监听", ready, timeout=40)

    retry("资产 Broker 接受连接", ready)
    uri = f"amqp://pop:{os.environ['POP_DATA_SECRET']}@{address}:5672/"
    with patch.dict(os.environ, POP_ASSET_AMQP_URI=uri):
        yield outage


def asset(client, kind, rid, product=0, quantity=0):
    """从实际可靠流取得对应首次请求号的资产回执。"""
    client.send("AssetCommand", kind, f"request_id: {rid} product_id: {product} quantity: {quantity}")
    receipt = client.read("ITEM_USE_PROGRESS" if kind == "ITEM_USE_QUERY" else "ASSET_RESULT",
                          "AssetReceipt", reliable=True)
    require(receipt.get("request_id") == str(rid), f"资产请求号错误 {receipt}")
    return receipt


def first_purchase(root, port, compiler, ticket, disconnected):
    """独立的客户端进程保存首次请求并提交，关闭前始终不读取成交回包。"""
    from session_admission import Client
    with connect(root, port, "localhost") as sock:
        buyer = Client(Protocol(compiler), sock)
        require(buyer.bind(ticket) == "SESSION_READY", "购买者认证失败")
        target = buyer.enter(502, 20)
        require(target.get("status") == "SESSION_READY", f"购买者未入场 {target}")
        buyer.sample(20)
        buyer.confirm(21)
        intent = dict(request=701, product=7, quantity=2)
        (root / "pending-purchase.json").write_text(json.dumps(intent))
        buyer.send("AssetCommand", "PURCHASE",
                   "request_id: {request} product_id: {product} quantity: {quantity}".format(**intent))
        require(disconnected.wait(45), "编排器未关闭首次购买的客户端")


def lose_first_reply(root, port, compiler, ticket, sql):
    """观测主库提交后关闭原进程，再允许另一个进程从磁盘恢复请求。"""
    spawn = multiprocessing.get_context("spawn")
    disconnected = spawn.Event()
    original = spawn.Process(target=first_purchase, args=(root, port, compiler, ticket, disconnected))
    original.start()
    operation = None
    try:
        def committed():
            nonlocal operation
            require(original.is_alive(), "原客户端在主库确认前退出")
            operation = sql("SELECT operation_id FROM phase6_player.asset_operation "
                            "WHERE character_id=502 AND request_id=701")
            return bool(operation)

        retry("首笔购买已提交", committed)
    finally:
        disconnected.set()
        original.join(8)
        if original.is_alive():
            original.kill()
            original.join()
    require(original.exitcode == 0, "原客户端退出失败")
    return operation


def check_assets(root, ports, tcp_client, issue, sql, outage):
    """丢弃首次成交回包并重启客户端，调用正式入口触发持久奖励、扣除和补偿。"""
    sql("USE phase6_player; INSERT INTO asset_product VALUES (7,1,7,51,2,TRUE);"
        "INSERT INTO asset_balance VALUES(502,'CURRENCY',1,50),(502,'ITEM',52,1)")
    saved = root / "pending-purchase.json"
    with tcp_client(ports[0]) as other:
        require(other.bind(issue(11)) == "SESSION_READY", "认证失败")
        require(other.enter(501, 11).get("status") == "SESSION_READY", "第一位玩家未入场")
        other.sample(11)
        other.confirm(12)
        sql(f"UPDATE admission_space SET spawn_x=4 WHERE space_id={SPACE}")
        original = lose_first_reply(root, ports[0], other.protocol.compiler, issue(12), sql)
        with tcp_client(ports[1]) as fresh:
            require(fresh.bind(issue(12)) == "SESSION_READY", "换网关认证失败")
            restored = fresh.enter(502, 30, reconnect=True)
            require(restored.get("status") == "SESSION_READY", f"购买者重连失败 {restored}")
            fresh.sample(30)
            fresh.confirm(31)
            intent = json.loads(saved.read_text())
            rid = intent["request"]
            queried = asset(fresh, "PURCHASE_QUERY", rid)
            require(queried.get("status") == "ASSET_COMMITTED" and
                    int(queried["balance"]) == 36 and int(queried["item_count"]) == 4 and
                    queried["operation_id"].strip('"') == original and len(original) == 32,
                    f"未找回原交易 {queried}")
            require(asset(fresh, "PURCHASE", rid, intent["product"], intent["quantity"]) == queried,
                    "相同购买没有返回原结果")
            require(asset(fresh, "PURCHASE", rid, 7, 1)["status"] == "ASSET_CONFLICT",
                    "同号修改数量仍然成功")
            again = asset(fresh, "PURCHASE", 702, 7, 2)
            require(again.get("status") == "ASSET_COMMITTED" and int(again["balance"]) == 22 and
                    int(again["item_count"]) == 8 and queried["operation_id"] != again["operation_id"],
                    f"再次主动购买结果错误 {again}")
            require(asset(other, "PURCHASE_QUERY", rid).get("status") == "ASSET_NOT_FOUND",
                    "另一角色能读取购买者的交易")

            require(action(other, 101, 1, restored).get("status") == "APPLIED", "初始伤害未提交")
            base = samples(fresh, 32)[502]
            require(int(base["health"]) == 90, f"购买者生命未降至90 {base}")
            deduction = asset(fresh, "ITEM_USE", 703, 51, 1)
            require(deduction.get("status") == "ASSET_COMMITTED" and
                    asset(fresh, "ITEM_USE_QUERY", 703).get("operation_id") == deduction["operation_id"], f"扣除结果错误 {deduction}")
            cursor = iter(range(40, 2000))
            retry("已扣物品效果公开一次", lambda: int(samples(fresh, next(cursor))[502]["health"]) == 97)
            cancelled = asset(fresh, "ITEM_USE", 704, 52, 1)
            require(cancelled.get("status") == "ASSET_COMMITTED", f"第二笔扣除失败 {cancelled}")
            retry("未配置效果的扣除补偿", lambda: sql("SELECT use_state FROM phase6_player.asset_operation "
                                                  "WHERE character_id=502 AND request_id=704") == "REFUNDED")
            require(asset(fresh, "ITEM_USE_QUERY", 704).get("progress") == "ITEM_REFUNDED",
                    "购买方未能查回补偿完成点")
            require(sql("SELECT quantity FROM phase6_player.asset_balance WHERE character_id=502 "
                        "AND asset_kind='ITEM' AND asset_id=52") == "1", "补偿数量错误")

            npc = dict(entity_id="503", entity_generation="1")
            retry("经济 NPC 的持久出生", lambda: sql("SELECT COUNT(*) FROM entity_life WHERE entity_id=503") == "1")
            with outage():
                for n in range(10):
                    require(action(fresh, 200+n, 1, npc).get("status") == "APPLIED", "致死动作未提交")
                retry("Broker 停机时世界死亡已提交", lambda: sql("SELECT COUNT(*) FROM world_asset_decision "
                                                       "WHERE entity_id=503 AND state='DEAD'") == "1")
                require(action(other, 102, 2).get("status") == "APPLIED", "奖励待投递时场景停止")
                require(sql("SELECT COUNT(*) FROM phase6_player.asset_ledger WHERE effect_kind='REWARD'") == "0",
                        "Broker 停机时提前入账")
            retry("恢复 Broker 后发奖", lambda: sql("SELECT quantity FROM phase6_player.asset_balance "
                                               "WHERE character_id=502 AND asset_kind='ITEM' AND asset_id=53") == "3")
            require(sql("SELECT COUNT(*) FROM phase6_player.asset_ledger WHERE effect_kind='REWARD'") == "1",
                    "同一次死亡多次发奖")
            print("跨网关按首次号查回交易，重复扣款 0，治疗 90→97，补偿 1，恢复后奖励 3", flush=True)
