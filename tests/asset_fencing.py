"""在隔离 MySQL 中验证两次并发购买、旧持有者隔离、重投和消费品补偿的事务边界。"""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import uuid

from data_recovery import retry

ROOT = Path(__file__).resolve().parents[1]


def require(condition, message):
    """仅打印本用例的角色、资产和状态，不记录数据库凭据。"""
    if not condition:
        raise AssertionError(message)


def exercise(sql):
    """同一角色经历一次写权交接；所有事务通过安装后的正式存储过程执行。"""
    sql("CREATE DATABASE actors; USE actors;\nSOURCE storage/player.sql\nSOURCE storage/assets.sql\n"
        "CREATE DATABASE world; USE world;\nSOURCE storage/tables/space_guard.sql\n"
        "SOURCE storage/settlement.sql\n")
    sql("USE actors; INSERT INTO player_character VALUES(501,11,1,TRUE);"
        "INSERT INTO asset_product VALUES(7,1,9,3,1,TRUE);"
        "INSERT INTO asset_balance VALUES(501,'CURRENCY',1,50);"
        "CALL pop_asset_owner(11,501,1,'owner-a');")
    sql("USE world; INSERT INTO space_guard(space_id,worker_instance_id,owner_epoch,desired_instance)"
        " VALUES(101,'scene-a',1,'scene-a');")

    def operation(kind, request, item, quantity, candidate, owner="owner-a", epoch=1,
                  space=0, generation=0):
        return json.loads(sql(f"USE actors; CALL pop_asset_operation('{kind}',11,501,1,"
                              f"{request},{item},{quantity},{space},{generation},"
                              f"'{owner}',{epoch},'{candidate}');"))

    with ThreadPoolExecutor(max_workers=2) as pool:
        futures = [pool.submit(operation, "BUY", 90, 7, 2, "a" * 31 + suffix) for suffix in "12"]
        first, second = (request.result() for request in futures)
    require(first == second and first["code"] == "committed" and first["balance"] == 32
            and first["count"] == 2, f"并发购买结果不一致 {first} {second}")
    sql("USE actors; UPDATE asset_product SET unit_price=999 WHERE product_id=7;")
    require(operation("BUY", 90, 7, 2, "b" * 32) == first, "重试采用了变更后的商品价格")
    require(operation("BUY", 90, 7, 1, "b" * 32)["code"] == "conflict", "同号异参未拒绝")
    move = json.dumps(dict(transfer_id="actor-501", character=501, source="owner-a", target="owner-b",
                           epoch=1, holder="coordinator", candidate=1))
    require(json.loads(sql(f"USE actors; CALL pop_move_player('move','{move}');"))["new_epoch"] == 2,
            "正式 Player 交接没有推进代次")
    require(operation("BUY", 91, 7, 1, "b" * 32)["code"] == "stale", "旧 owner 完成新资产操作")
    require(operation("QUERY_BUY", 90, 0, 0, "", "owner-b", 2) == first,
            "接管后原交易不可查询")
    require(sql("USE actors; SELECT COUNT(*) FROM asset_ledger") == "2", "同一购买重复产生流水")

    def claim(db):
        row = json.loads(sql(f"USE {db}; CALL pop_asset_claim();"))
        require(row is not None, f"{db} 未生成预期的可靠事件")
        event = json.loads(row["body"])
        require(sql(f"USE {db}; CALL pop_asset_verify('{row['body']}')") == "1",
                f"{db} 原始事件无法验证")
        sql(f"USE {db}; CALL pop_asset_delivery('{event['id']}',{row['epoch']},TRUE);")
        return row["body"], event

    def world(cmd, stable, entity, gen, who, item, quantity, health, candidate,
              owner="scene-a", epoch=1):
        return json.loads(sql(f"USE world; CALL pop_asset_world('{cmd}',101,'{owner}',"
                              f"{epoch},'{stable}',{entity},{gen},{who},{item},{quantity},"
                              f"{health},'{candidate}',0);"))

    claim("actors")
    spent = operation("USE", 92, 3, 1, "c" * 32, "owner-b", 2, 101, 1)
    require(spent["code"] == "committed" and spent["count"] == 1, "道具扣除失败")
    activation, _ = claim("actors")
    for _ in range(2):
        sql(f"USE world; CALL pop_asset_activate_event('{activation}');")
    sql("USE world; INSERT INTO avatar_transfer(transfer_id,character_id,source_space,target_space,"
        "old_epoch,state,session_epoch) VALUES('left',501,101,102,1,'ACTIVATED',1),"
        "('returned',501,102,101,2,'ACTIVATED',2);")
    cancel = world("APPLY", spent["op"], 0, 0, 0, 0, 0, 99, "")
    require(cancel["state"] == "CANCEL_COMMITTED", f"取消未持久 {cancel}")
    require(world("APPLY", spent["op"], 0, 0, 0, 0, 0, 99, "") == cancel,
            "已提交取消被改成生效")
    body, _ = claim("world")
    for _ in range(2):
        sql(f"USE actors; CALL pop_asset_stage('{body}'); CALL pop_asset_apply_one('owner-a');")
    require(sql("USE actors; SELECT COUNT(*) FROM asset_inbox") == "0",
            "旧 owner 在角色提交前确认接收")
    sql("USE actors; CALL pop_asset_apply_one('owner-b');")
    require(sql(f"USE actors; CALL pop_asset_stage('{body}');") == "1", "重投原取消未确认")
    restored = operation("QUERY_USE", 92, 0, 0, "", "owner-b", 2)
    require(restored["progress"] == "REFUNDED" and
            operation("USE", 92, 3, 1, "d" * 32, "owner-b", 2, 101, 1) == spent,
            "查询没有区分补偿完成与原始扣除回执")
    require(sql("USE actors; SELECT quantity FROM asset_balance WHERE asset_kind='ITEM'") == "2"
            and sql("USE actors; SELECT COUNT(*) FROM asset_ledger WHERE effect_kind='REFUND'") == "1",
            "取消没有且仅有一次恢复原物品")

    life = world("BIRTH", "", 800, 1, 0, 0, 0, 0, "d" * 32)["life"]
    death = world("DEATH", life, 800, 1, 501, 3, 4, 0, "e" * 32)
    require(world("DEATH", life, 800, 1, 501, 3, 4, 0, "f" * 32) == death,
            "同一出生重复致死产生了第二个结算")
    require(world("DEATH", life, 800, 1, 501, 3, 5, 0, "f" * 32)["code"] == "conflict",
            "同一结算可改变奖励")
    require(world("BIRTH", "", 800, 1, 0, 0, 0, 0, "f" * 32,
                  "obsolete", 1)["code"] == "stale", "过期 Scene 可以提交出生")
    reward, _ = claim("world")
    for _ in range(2):
        sql(f"USE actors; CALL pop_asset_stage('{reward}'); CALL pop_asset_apply_one('owner-b');")
    require(sql("USE actors; SELECT quantity FROM asset_balance WHERE asset_kind='ITEM'") == "6",
            "重投死亡事件改变了已发奖励")
    empty_life = world("BIRTH", "", 801, 1, 0, 0, 0, 0, "1" * 32)["life"]
    empty = world("DEATH", empty_life, 801, 1, 0, 0, 0, 0, "2" * 32)
    require(empty["state"] == "DEAD" and
            world("DEATH", empty_life, 801, 1, 0, 0, 0, 0, "3" * 32) == empty and
            sql("SELECT COUNT(*) FROM world.asset_outbox WHERE character_id=0") == "0",
            "无获奖角色的持久死亡重复结算或产生了奖励")
    print("并发购买、角色守卫、互斥决定、取消补偿及死亡奖励重投均通过", flush=True)


def shard_delivery(sql, start):
    """两个独立角色库共用世界事件源，错实例暂存后由正确 owner 回投。"""
    for shard, who in enumerate((502, 501)):
        sql(f"CREATE DATABASE actors{shard}; USE actors{shard};\nSOURCE storage/player.sql\n"
            f"SOURCE storage/assets.sql\nGRANT ALL ON actors{shard}.* TO 'asset'@'%';"
            f"INSERT INTO player_character VALUES({who},11,1,TRUE);"
            f"CALL pop_asset_owner(11,{who},1,'owner-{shard}');")
    sql("GRANT ALL ON world.* TO 'asset'@'%';")
    start(0, "owner-0")
    for n, who in enumerate((502, 501)):
        life = f"{100 + n:032x}"
        death = f"{200 + n:032x}"
        sql(f"USE world; CALL pop_asset_world('BIRTH',101,'scene-a',1,'',{900+n},1,0,0,0,0,'{life}',0);"
            f"CALL pop_asset_world('DEATH',101,'scene-a',1,'{life}',{900+n},1,{who},42,6,0,'{death}',0);")
    retry("桶零收到本桶奖励", lambda: sql("SELECT quantity FROM actors0.asset_balance "
                                             "WHERE character_id=502 AND asset_id=42") == "6", timeout=25)
    retry("接收进程离线时桶一仍获 Broker 确认", lambda: sql("SELECT state FROM world.asset_outbox "
                                                    "WHERE character_id=501 AND operation_id="
                                                    "'000000000000000000000000000000c9'") == "SENT",
          timeout=15)
    start(1, "other-worker")
    retry("错实例把桶一的事件暂存", lambda: sql("SELECT COUNT(*) FROM actors1.asset_delivery_pending "
                                               "WHERE character_id=501") == "1", timeout=15)
    require(sql("SELECT COUNT(*) FROM actors1.asset_balance") == "0", "错实例入账")
    start(1, "owner-1")
    retry("正确实例认领已暂存的奖励", lambda: sql("SELECT quantity FROM actors1.asset_balance "
                                                 "WHERE character_id=501 AND asset_id=42") == "6", timeout=15)
    require(sql("SELECT COUNT(*) FROM actors0.asset_inbox WHERE event_id LIKE 'death_reward:%'") == "1"
            and sql("SELECT COUNT(*) FROM actors1.asset_inbox WHERE event_id LIKE 'death_reward:%'") == "1",
            "事件被投至错误的接收库")
    print("真实 RabbitMQ 将两个角色桶分别入账，错实例暂存由现持有者完成", flush=True)


def main():
    """独立私网中启动主库及单节点 Broker，退出时删除该轮所有容器和数据卷。"""
    from data_recovery import call
    driver = Path(sys.argv[1]).resolve()
    name = "pop-asset-" + uuid.uuid4().hex[:16]
    network = name + "-net"
    env = dict(os.environ, MYSQL_ROOT_PASSWORD=secrets.token_hex(24),
               MYSQL_USER="asset", MYSQL_DATABASE="actors_test", MYSQL_PASSWORD=secrets.token_hex(24),
               RABBITMQ_DEFAULT_USER="asset", RABBITMQ_DEFAULT_PASS=secrets.token_hex(24),
               RABBITMQ_SERVER_ADDITIONAL_ERL_ARGS="+S 2:2")
    with ExitStack() as stack:
        call(["docker", "network", "create", "--internal", network])
        stack.callback(call, ["docker", "network", "rm", network])

        def container(suffix, image, args):
            handle = name + suffix
            call(["docker", "run", "-d", "--name", handle, "--network", network, *args, image], env=env)
            stack.callback(call, ["docker", "rm", "-fv", handle])
            return handle

        db = container("-db", "mysql:8.0.44", ["-e", "MYSQL_ROOT_PASSWORD", "-e", "MYSQL_USER",
                       "-e", "MYSQL_DATABASE", "-e", "MYSQL_PASSWORD", "--mount",
                       f"type=bind,src={ROOT/'storage'},dst=/opt/pop/storage,ro"])
        broker = container("-mq", "rabbitmq:3.12.1", ["-e", "RABBITMQ_DEFAULT_USER",
                           "-e", "RABBITMQ_DEFAULT_PASS", "-e", "RABBITMQ_SERVER_ADDITIONAL_ERL_ARGS"])

        def address(handle):
            return call(["docker", "inspect", "-f",
                         "{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}", handle]).stdout.strip()

        def run(statement, check=True):
            return subprocess.run(["docker", "exec", "-i", "-w", "/opt/pop", "-e", "MYSQL_PWD",
                                   db, "mysql", "--protocol=TCP", "-h127.0.0.1", "-uroot",
                                   "-B", "-r", "-N"], input=statement, text=True, capture_output=True,
                                  env=dict(env, MYSQL_PWD=env["MYSQL_ROOT_PASSWORD"]),
                                  check=check, timeout=10)

        retry("角色分片主库上线", lambda: run("SELECT 1", False).stdout.strip() == "1", timeout=90)

        def sql(statement):
            reply = run(statement, False)
            require(reply.returncode == 0 and "ERROR " not in reply.stderr, reply.stderr)
            return reply.stdout.strip()

        exercise(sql)
        settings = dict(env, POP_WORLD=name, POP_DB_HOST=address(db), POP_DB_USER="asset",
                        POP_DB_PASSWORD=env["MYSQL_PASSWORD"], POP_DB_NAME="world",
                        POP_PLAYER_MYSQL_HOST=address(db), POP_PLAYER_MYSQL_USER="asset",
                        POP_PLAYER_MYSQL_PASSWORD=env["MYSQL_PASSWORD"], POP_ASSET_PLAYER_SHARDS="2",
                        POP_ASSET_AMQP_URI=f"amqp://asset:{env['RABBITMQ_DEFAULT_PASS']}@{address(broker)}/")

        def start(shard, instance):
            """每个进程只能访问自己的角色库配置，两个活跃实例可共享同一个订阅。"""
            process = subprocess.Popen([driver, instance], stdin=subprocess.PIPE,
                        env=dict(settings, POP_ASSET_PLAYER_SHARD=str(shard),
                                 POP_PLAYER_MYSQL_DATABASE=f"actors{shard}"))
            def stop():
                process.stdin.close()
                try:
                    require(process.wait(timeout=12) == 0, "资产传递进程意外退出")
                finally:
                    if process.poll() is None:
                        process.kill()
                        process.wait()
            stack.callback(stop)

        shard_delivery(sql, start)


if __name__ == "__main__":
    main()
