"""在两个隔离角色分片与 RabbitMQ 上核对交易批准、决定后重启、取消和同桶交割。"""

from contextlib import contextmanager, ExitStack
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import uuid

from data_recovery import call, retry

ROOT = Path(__file__).resolve().parents[1]


@contextmanager
def market_cluster(driver):
    """MySQL 的三个独立库分别作为交易域及两个角色桶，每个 Worker 只连接自己的角色库。"""
    name = "pop-market-" + uuid.uuid4().hex[:12]
    db, broker = name + "-db", name + "-mq"
    env = dict(os.environ, MYSQL_ROOT_PASSWORD=secrets.token_hex(24),
               MYSQL_USER="market", MYSQL_PASSWORD=secrets.token_hex(24), MYSQL_DATABASE="market",
               RABBITMQ_DEFAULT_USER="market", RABBITMQ_DEFAULT_PASS=secrets.token_hex(24),
               RABBITMQ_SERVER_ADDITIONAL_ERL_ARGS="+S 2:2")
    with ExitStack() as stack:
        call(["docker", "network", "create", "--internal", name])
        stack.callback(call, ["docker", "network", "rm", name])

        def container(handle, image, fields, extra=()):
            args = [arg for field in fields for arg in ("-e", field)]
            call(["docker", "run", "-d", "--name", handle, "--network", name,
                  *args, *extra, image], env=env)
            stack.callback(call, ["docker", "rm", "-fv", handle])
            return call(["docker", "inspect", "-f",
                         "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}", handle]).stdout.strip()

        host = container(db, "mysql:8.0.44",
                         ("MYSQL_ROOT_PASSWORD", "MYSQL_USER", "MYSQL_PASSWORD", "MYSQL_DATABASE"),
                         ("--mount", f"type=bind,src={ROOT/'storage'},dst=/opt/pop/storage,ro"))
        mq = container(broker, "rabbitmq:3.12.1",
                       ("RABBITMQ_DEFAULT_USER", "RABBITMQ_DEFAULT_PASS", "RABBITMQ_SERVER_ADDITIONAL_ERL_ARGS"))

        def sql(statement, check=True):
            run = subprocess.run(["docker", "exec", "-i", "-w", "/opt/pop", "-e", "MYSQL_PWD", db,
                                  "mysql", "--protocol=TCP", "-h127.0.0.1", "-uroot", "-BNr", "market"],
                                 input=statement, text=True, capture_output=True,
                                 env=dict(env, MYSQL_PWD=env["MYSQL_ROOT_PASSWORD"]), timeout=10)
            if check and (run.returncode or "ERROR " in run.stderr):
                raise RuntimeError(run.stderr)
            return run.stdout.strip()

        retry("市场测试主写库上线", lambda: sql("SELECT 1", False) == "1", timeout=75)
        sql("SOURCE storage/market.sql\n")
        passwords = [secrets.token_hex(24) for _ in range(2)]
        for shard in range(2):
            sql(f"CREATE DATABASE actor{shard}; CREATE USER 'shard{shard}'@'%' IDENTIFIED BY '{passwords[shard]}';"
                f"GRANT SELECT ON market.market_outbox TO 'shard{shard}'@'%';"
                f"GRANT ALL ON actor{shard}.* TO 'shard{shard}'@'%';"
                f"USE actor{shard};\nSOURCE storage/player.sql\nSOURCE storage/assets.sql\n"
                "SOURCE storage/market_player.sql\n")
        process_base = {k: v for k, v in os.environ.items()
                        if not k.startswith(("POP_", "MYSQL_", "RABBITMQ_"))}
        settings = dict(process_base, POP_WORLD=name, POP_DB_HOST=host, POP_DB_USER="market",
                        POP_DB_PASSWORD=env["MYSQL_PASSWORD"], POP_DB_NAME="market",
                        POP_ASSET_PLAYER_SHARDS="2",
                        POP_MARKET_ENABLED="1",
                        POP_ASSET_AMQP_URI=f"amqp://market:{env['RABBITMQ_DEFAULT_PASS']}@{mq}/")
        workers = {}

        def stop(who):
            process = workers.pop(who, None)
            if process is not None:
                process.stdin.close()
                try:
                    assert process.wait(timeout=12) == 0
                finally:
                    if process.poll() is None:
                        process.kill()
                        process.wait()

        def start(who):
            if who == "coordinator":
                args = [driver, "coordinator", ""]
                process_env = settings
            else:
                shard = who % 2
                args = [driver, "worker", f"owner-{who}"]
                process_env = dict(settings, POP_ASSET_PLAYER_SHARD=str(shard),
                                   POP_DB_USER=f"shard{shard}", POP_DB_PASSWORD=passwords[shard],
                                   POP_PLAYER_MYSQL_HOST=host, POP_PLAYER_MYSQL_USER=f"shard{shard}",
                                   POP_PLAYER_MYSQL_PASSWORD=passwords[shard],
                                   POP_PLAYER_MYSQL_DATABASE=f"actor{shard}")
            process = subprocess.Popen(args, stdin=subprocess.PIPE, env=process_env)
            workers[who] = process
            stack.callback(stop, who)

        def command(who, act, rid=0, order="", **kwargs):
            msg = dict(action=act, request_id=str(rid), order_id=order, **kwargs)
            proc = subprocess.run([driver, "command", str(who)], env=settings, text=True,
                                  input=json.dumps(msg), capture_output=True, check=True, timeout=8)
            return json.loads(proc.stdout)

        yield sql, command, start, stop


def exercise(sql, command, start, stop):
    """验证首次请求恢复、跨库幂等推进、单库双持有者协同与稳定实例属性。"""
    def wait_for(who, order, state):
        def observe():
            row = command(who, "QUERY", order=order)
            return row.get("code") == "OK" and row["orders"][0]["state"] == state
        retry(f"订单 {order} 到达 {state}", observe, timeout=25)

    for who in (10, 11, 12):
        sql(f"USE actor{who % 2}; INSERT INTO player_character VALUES({who},{who},1,TRUE);"
            f"CALL pop_asset_owner({who},{who},1,'owner-{who}');")
    sql("INSERT INTO market_policy VALUES(71,1,FALSE,1,100,10),(72,1,TRUE,1,100,1);"
        "INSERT INTO actor0.asset_balance VALUES(10,'ITEM',71,6),(12,'CURRENCY',1,20);"
        "INSERT INTO actor1.asset_balance VALUES(11,'CURRENCY',1,20);")
    for who in (10, 11, 12, "coordinator"):
        start(who)

    def create(rid, item=71, qty=2, piece=""):
        return command(10, "CREATE", rid, item_id=item, quantity=qty, currency_id=1,
                       price=7, instance_id=piece)

    first = create(901)
    assert first["code"] == "OK", first
    tid = first["orders"][0]["orderId"]
    wait_for(10, tid, "LISTED")
    assert create(901)["orders"][0]["orderId"] == tid
    assert create(901, qty=1)["code"] == "CONFLICT"
    assert command(10, "QUERY", 901)["orders"][0]["orderId"] == tid
    assert command(11, "LIST")["orders"][0]["orderId"] == tid
    # 只阻拦决定发出时刻，保留已提交决定及两笔真实 Outbox 指令。
    sql("CREATE TRIGGER pause_commit BEFORE INSERT ON market_outbox FOR EACH ROW "
        "SET NEW.due_at=IF(NEW.body->>'$.stage'='COMMIT',TIMESTAMPADD(DAY,1,NOW(6)),NEW.due_at);")
    bought = command(11, "BUY", 801, tid)
    assert bought["code"] == "OK", bought
    wait_for(10, tid, "COMMIT_DECIDED")
    stop("coordinator")
    assert command(11, "CANCEL", 802, tid)["orders"][0]["state"] == "COMMIT_DECIDED"
    assert sql("SELECT quantity FROM actor1.asset_balance WHERE character_id=11 AND asset_kind='CURRENCY'") == "13"
    assert sql("SELECT COUNT(*) FROM actor1.asset_balance WHERE asset_kind='ITEM'") == "0"
    sql("DROP TRIGGER pause_commit; UPDATE market_outbox SET due_at=NOW(6) WHERE NOT sent;")
    start("coordinator")
    wait_for(11, tid, "COMPLETED")
    assert command(11, "BUY", 801, tid)["orders"][0]["state"] == "COMPLETED"
    assert sql("SELECT quantity FROM actor0.asset_balance WHERE character_id=10 AND asset_kind='CURRENCY'") == "7"
    assert sql("SELECT quantity FROM actor1.asset_balance WHERE asset_kind='ITEM'") == "2"
    assert sql("SELECT quantity FROM actor0.asset_balance WHERE character_id=10 AND asset_kind='ITEM'") == "4"
    assert sql("SELECT COUNT(*) FROM actor1.market_asset_ledger") == "2"

    cancelled = create(902)["orders"][0]["orderId"]
    wait_for(10, cancelled, "LISTED")
    assert command(12, "CANCEL", 302, cancelled)["code"] == "DENIED"
    command(10, "CANCEL", 903, cancelled)
    wait_for(10, cancelled, "ABORTED")
    assert sql("SELECT quantity FROM actor0.asset_balance WHERE character_id=10 AND asset_kind='ITEM'") == "4"
    unique = "c" * 32
    sql(f"INSERT INTO actor0.market_item_instance VALUES('{unique}',10,72,JSON_OBJECT('roll',17),NULL);")
    gear = create(904, item=72, qty=1, piece=unique)["orders"][0]["orderId"]
    wait_for(10, gear, "LISTED")
    command(12, "BUY", 303, gear)
    wait_for(12, gear, "COMPLETED")
    assert sql(f"SELECT CONCAT(character_id,':',attributes->>'$.roll') FROM actor0.market_item_instance "
               f"WHERE instance_id='{unique}' AND locked_by IS NULL") == "12:17"
    assert sql("SELECT COUNT(*) FROM actor0.asset_capacity_reservation") == "0"
    assert command(11, "QUERY", order=gear)["code"] == "NOT_FOUND"
    assert command(11, "CANCEL", 803, gear)["code"] == "DENIED"

    cross = command(12, "CREATE", 304, item_id=72, quantity=1, currency_id=1,
                    price=5, instance_id=unique)["orders"][0]["orderId"]
    wait_for(12, cross, "LISTED")
    assert sql(f"SELECT locked_by FROM actor0.market_item_instance WHERE instance_id='{unique}'") == cross
    command(11, "BUY", 804, cross)
    wait_for(11, cross, "COMPLETED")
    assert sql(f"SELECT COUNT(*) FROM actor0.market_item_instance WHERE instance_id='{unique}'") == "0"
    assert sql(f"SELECT CONCAT(character_id,':',attributes->>'$.roll') FROM actor1.market_item_instance "
               f"WHERE instance_id='{unique}' AND locked_by IS NULL") == "11:17"

    # 卖家已预留本币的接收容量；游戏购买不能占用本单取消时返还物品的空间。
    sql("UPDATE actor0.asset_balance SET quantity=18446744073709551615 WHERE "
        "character_id=10 AND asset_kind='ITEM' AND asset_id=71; "
        "INSERT INTO actor0.asset_product VALUES(88,1,1,71,2,TRUE);")
    hold = create(905)["orders"][0]["orderId"]
    wait_for(10, hold, "LISTED")
    purchase = json.loads(sql("USE actor0; CALL pop_asset_operation("
                              "'BUY',10,10,1,3000,88,1,0,0,'owner-10',1,REPEAT('a',32));"))
    assert (purchase["code"], purchase["reason"]) == ("rejected", "capacity_exceeded"), purchase
    command(10, "CANCEL", 906, hold)
    wait_for(10, hold, "ABORTED")
    assert sql("SELECT quantity FROM actor0.asset_balance WHERE character_id=10 "
               "AND asset_kind='ITEM' AND asset_id=71") == "18446744073709551615"

    # 原预留消息迟于撤销到达，角色侧的释放终态阻止它重新扣除物品。
    sql("CREATE TRIGGER pause_prepare BEFORE INSERT ON market_outbox FOR EACH ROW "
        "SET NEW.due_at=IF(NEW.body->>'$.stage'='PREPARE',TIMESTAMPADD(DAY,1,NOW(6)),NEW.due_at);")
    late = create(907)["orders"][0]["orderId"]
    command(10, "CANCEL", 908, late)
    wait_for(10, late, "ABORTED")
    sql("DROP TRIGGER pause_prepare; UPDATE market_outbox SET due_at=NOW(6) WHERE NOT sent;")
    retry("迟到的预留在角色分片确认为已拒绝", lambda: sql(
        f"SELECT body->>'$.outcome' FROM actor0.market_outbox WHERE "
        f"event_id='{late}:10:PREPARE:reply'") == "REJECTED")
    assert sql(f"SELECT COUNT(*) FROM actor0.market_asset_ledger WHERE trade='{late}'") == "0"
    print("跨分片交易在决定后重启并双方各结算一次，取消退回数量，同分片独立物品保留属性", flush=True)


if __name__ == "__main__":
    with market_cluster(Path(sys.argv[1]).resolve()) as cluster:
        exercise(*cluster)
