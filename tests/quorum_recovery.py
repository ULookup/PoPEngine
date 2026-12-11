"""隔离启动三个 MySQL 成员，验证主节点退出后资产可查以及少数派的写保护。"""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import json
import os
from pathlib import Path
import secrets
import subprocess
import time
import uuid


def main():
    """使用本轮的容器、数据卷和网络，透过正式存储过程观察资产与交接回执。"""
    network = "pop-quorum-" + uuid.uuid4().hex[:10]
    group = str(uuid.uuid4())
    password = secrets.token_hex(16)
    env = dict(os.environ, MYSQL_ROOT_PASSWORD=password, MYSQL_PWD=password)
    nodes = [network + "-" + str(i) for i in range(1, 4)]
    root = Path(__file__).resolve().parents[1]
    source = ",".join(node + ":33061" for node in nodes)

    def docker(*args, **kwargs):
        return subprocess.run(["docker", *args], env=env, capture_output=True,
                              text=True, timeout=60, check=True, **kwargs)

    def sql(node, statement):
        return docker("exec", "-i", "-e", "MYSQL_PWD", "-w", "/opt/pop", node,
                      "mysql", "-uroot", "-NB", input=statement + "\n").stdout.strip()

    def wait_for(label, probe, seconds=65):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            try:
                value = probe()
                if value:
                    return value
            except subprocess.CalledProcessError:
                pass
            time.sleep(.35)
        raise RuntimeError(label)

    def launch(index, node):
        docker("run", "-d", "--name", node, "--hostname", node, "--network", network,
               "-e", "MYSQL_ROOT_PASSWORD", "-v", f"{root}/storage:/opt/pop/storage:ro",
               "mysql:8.0.44", f"--server-id={index}", "--gtid-mode=ON",
               "--enforce-gtid-consistency=ON", "--plugin-load-add=group_replication.so",
               "--loose-group-replication-start-on-boot=OFF", f"--loose-group-replication-group-name={group}",
               f"--loose-group-replication-local-address={node}:33061", f"--loose-group-replication-group-seeds={source}",
               "--loose-group-replication-recovery-get-public-key=ON", "--loose-group-replication-member-expel-timeout=0",
               "--loose-group-replication-unreachable-majority-timeout=4", "--loose-group-replication-exit-state-action=READ_ONLY",
               "--innodb-buffer-pool-size=64M", "--performance-schema=ON")
        wait_for("MySQL 初始化超时 " + node,
                 lambda: sql(node, "SELECT @@skip_networking") == "0")
        # 初始化镜像的本地账号不应作为各成员互不相交的业务 GTID。
        sql(node, "SET GLOBAL super_read_only=OFF; SET sql_log_bin=0; RESET MASTER; "
                  f"CREATE USER 'recovery'@'%' IDENTIFIED BY '{password}'; "
                  "GRANT REPLICATION SLAVE ON *.* TO 'recovery'@'%'")

    members = "performance_schema.replication_group_members"
    purchase = ("CALL pop_asset_operation('{kind}',11,501,1,{rid},{item},{count},"
                "0,0,'worker-a',1,'{rid:032x}')")

    def run_asset(node, kind, rid):
        buying = int(kind == "BUY")
        return json.loads(sql(node, "SET SESSION group_replication_consistency='BEFORE_AND_AFTER'; "
                              "USE actors; " + purchase.format(kind=kind, rid=rid,
                              item=7 * buying, count=buying)))

    with ExitStack() as cleanup:
        docker("network", "create", "--internal", network)
        cleanup.callback(docker, "network", "rm", network)
        for node in nodes:
            cleanup.callback(subprocess.run, ["docker", "rm", "-fv", node],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with ThreadPoolExecutor(max_workers=3) as pool:
            tasks = [pool.submit(launch, i, node) for i, node in enumerate(nodes, 1)]
            for task in tasks:
                task.result()
        for i, node in enumerate(nodes):
            start = f"START GROUP_REPLICATION USER='recovery',PASSWORD='{password}'"
            if i == 0:
                start = "SET GLOBAL group_replication_bootstrap_group=ON; " + start + "; SET GLOBAL group_replication_bootstrap_group=OFF"
            try:
                sql(node, start)
            except subprocess.CalledProcessError as error:
                logs = docker("logs", "--tail", "15", node)
                detail = (error.stderr + logs.stderr).replace(password, "<redacted>")
                raise RuntimeError(detail) from None
            wait_for("未加入多数派 " + node, lambda: sql(node, f"SELECT COUNT(*) FROM {members} "
                     "WHERE member_state='ONLINE'") == str(i + 1))
        first = nodes[0]
        sql(first, "CREATE DATABASE actors; USE actors;\nSOURCE storage/player.sql\n"
                   "SOURCE storage/assets.sql\nINSERT INTO player_character VALUES(501,11,1,TRUE);"
                   "INSERT INTO asset_product VALUES(7,1,9,3,1,TRUE);"
                   "INSERT INTO asset_balance VALUES(501,'CURRENCY',1,50);"
                   "CALL pop_asset_owner(11,501,1,'worker-a')")
        paid = run_asset(first, "BUY", 701)
        if paid["code"] != "committed" or paid["balance"] != 41:
            raise RuntimeError("多数派未确认初始购买")
        docker("kill", first)

        def elected():
            for node in nodes[1:]:
                if sql(node, f"SELECT COUNT(*) FROM {members} WHERE member_host=@@hostname "
                       "AND member_role='PRIMARY' AND member_state='ONLINE' AND @@super_read_only=0") == "1":
                    return node
        primary = wait_for("未选出新的主节点", elected)
        if run_asset(primary, "QUERY_BUY", 701) != paid or run_asset(primary, "BUY", 701) != paid:
            raise RuntimeError("故障接管后原交易不可查或重复扣款")
        if run_asset(primary, "BUY", 702)["balance"] != 32:
            raise RuntimeError("剩余两个成员未继续结算")
        print("主节点退出后两成员选主成功，交易 701 可原号重试，702 已提交", flush=True)
        peer, = [node for node in nodes[1:] if node != primary]
        docker("kill", peer)
        wait_for("少数派没有退出可写状态", lambda: sql(primary, "SELECT @@super_read_only") == "1")
        transfer = dict(transfer_id="minority", character=501, holder="control-a", candidate=1,
                        source="worker-a", target="worker-b", epoch=1)
        for statement in (purchase.format(kind="BUY", rid=703, item=7, count=1),
                          f"CALL pop_move_player('move','{json.dumps(transfer)}')"):
            try:
                sql(primary, "USE actors; " + statement)
            except subprocess.CalledProcessError as error:
                if "ERROR 1290" not in error.stderr and "ERROR 3100" not in error.stderr:
                    raise RuntimeError("写入返回了非只读错误 " + error.stderr) from None
            else:
                raise RuntimeError("少数派接受了新写入")
        if sql(primary, "USE actors; SELECT COUNT(*) FROM asset_operation WHERE request_id=703;"
               "SELECT COUNT(*) FROM player_transfer WHERE transfer_id='minority';"
               "SELECT player_owner_epoch FROM player_owner_guard WHERE character_id=501") != "0\n0\n1":
            raise RuntimeError("少数派留下了资产或归属写入")
        print("少数派进入只读，购买 703 和 Player 交接均拒绝，代次仍为 1", flush=True)


if __name__ == "__main__":
    main()
