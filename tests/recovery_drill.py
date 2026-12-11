"""在独立的源库与恢复库中，用一致备份、兼容字段和 binlog 验证可恢复的提交边界。"""

from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import secrets
import subprocess
import time
import tempfile
import uuid

TESTS = Path(__file__).resolve().parent
COMPOSE = TESTS.parent / "deploy/compose.yaml"


def main():
    """专用项目名绑定本次数据卷。整个演练不接收现有实例名或数据库地址。"""
    prefix = "pop-drill-" + uuid.uuid4().hex[:12]
    env = dict(os.environ, POP_DB_ROOT_PASSWORD=secrets.token_hex(24),
               POP_DB_PASSWORD=secrets.token_hex(24), POP_S3_SECRET=secrets.token_hex(24))
    env["MYSQL_PWD"] = env["POP_DB_ROOT_PASSWORD"]

    def compose(site, *args, **kwargs):
        return subprocess.run(["docker", "compose", "-f", str(COMPOSE), "-p",
                               prefix + "-" + site, *args], check=True, env=env,
                              timeout=180, **kwargs)

    def in_db(site, *args, **kwargs):
        return compose(site, "exec", "-T", "-e", "MYSQL_PWD", "mysql", *args, **kwargs)

    def sql(site, query):
        try:
            reply = in_db(site, "sh", "-c", 'cd /opt/pop && exec mysql -uroot -N -B pop_world',
                          input=query + "\n", capture_output=True, text=True)
        except subprocess.CalledProcessError as error:
            code = re.search(r"ERROR (\d+)", error.stderr or "")
            raise RuntimeError(f"MySQL {site} 失败 {code[1] if code else error.returncode}") from None
        return reply.stdout.strip()

    def log_position():
        filename, pos, *_ = sql("source", "SHOW MASTER STATUS").split("\t")
        return filename, int(pos)

    with ExitStack() as stack, tempfile.TemporaryDirectory(prefix=prefix) as temp:
        for site in ("source", "restore"):
            stack.callback(compose, site, "down", "--volumes", "--remove-orphans")
            compose(site, "up", "-d", "--wait", "--wait-timeout", "110", "mysql")

        source_id = compose("source", "ps", "-q", "mysql",
                            capture_output=True, text=True).stdout.strip()
        restore_net = prefix + "-restore_default"
        subprocess.run(["docker", "network", "connect", "--alias", "drill-origin",
                        restore_net, source_id], check=True)
        stack.callback(subprocess.run, ["docker", "network", "disconnect",
                                       restore_net, source_id], check=True)
        replica_secret = secrets.token_hex(16)
        sql("source", f"CREATE USER 'drill_log'@'%' IDENTIFIED BY '{replica_secret}'; "
            "GRANT REPLICATION SLAVE ON *.* TO 'drill_log'@'%'")
        old_writer = ("INSERT INTO space_guard "
                      "(space_id,worker_instance_id,owner_epoch,desired_instance) "
                      "VALUES ({},'worker-a',1,'worker-a')")
        sql("source", old_writer.format(101))
        sql("source", "CREATE DATABASE actors; USE actors;\nSOURCE storage/player.sql\n"
            "SOURCE storage/assets.sql\nINSERT INTO player_character VALUES(501,11,1,TRUE);"
            "INSERT INTO asset_product VALUES(7,1,9,3,1,TRUE);"
            "INSERT INTO asset_balance VALUES(501,'CURRENCY',1,50);"
            "CALL pop_asset_owner(11,501,1,'worker-a')")

        def purchase(site, kind, rid):
            """使用与 Player 相同的正式过程提交或查询一次确定身份的购买。"""
            item, amount = (7, 1) if kind == "BUY" else (0, 0)
            return json.loads(sql(site, f"USE actors; CALL pop_asset_operation('{kind}',"
                                  f"11,501,1,{rid},{item},{amount},0,0,'worker-a',1,'{rid:032x}')"))

        backup = Path(temp) / "base.sql"
        with backup.open("wb") as stream:
            in_db("source", "mysqldump", "-uroot", "--single-transaction",
                  "--source-data=2", "--routines", "--set-gtid-purged=OFF",
                  "--databases", "pop_world", "actors", stdout=stream)
        point = re.search(rb"(?:MASTER|SOURCE)_LOG_FILE='([\w.-]+)', (?:MASTER|SOURCE)_LOG_POS=(\d+)",
                          backup.read_bytes())
        if not point:
            raise RuntimeError("一致备份未记录 binlog 坐标")
        filename, start = point[1].decode(), int(point[2])

        migration = TESTS / "fixtures/cluster/space_guard_add_rollout_note.sql"
        sql("source", migration.read_text(encoding="utf-8"))
        sql("source", old_writer.format(102))
        sql("source", "UPDATE space_guard SET rollout_note='prepared' WHERE space_id=102")
        bought = purchase("source", "BUY", 701)
        if bought["code"] != "committed" or bought["balance"] != 41:
            raise RuntimeError(f"边界内购买未提交 {bought}")
        end_file, end = log_position()
        # 边界后的真实提交用于验证 stop-position 确实生效。
        sql("source", old_writer.format(103))
        if purchase("source", "BUY", 702)["code"] != "committed":
            raise RuntimeError("边界后的第二笔购买未提交")
        if filename != end_file:
            raise RuntimeError("本轮短演练发生日志轮换，需按文件序列恢复")
        with backup.open("rb") as stream:
            in_db("restore", "mysql", "-uroot", stdin=stream)
        sql("restore", "SET GLOBAL server_id=2")
        sql("restore", f"CHANGE REPLICATION SOURCE TO SOURCE_HOST='drill-origin', "
            f"SOURCE_USER='drill_log', SOURCE_PASSWORD='{replica_secret}', "
            f"GET_SOURCE_PUBLIC_KEY=1, SOURCE_LOG_FILE='{filename}', SOURCE_LOG_POS={start}")
        sql("restore", f"START REPLICA UNTIL SOURCE_LOG_FILE='{filename}', SOURCE_LOG_POS={end}")
        deadline = time.monotonic() + 45
        while True:
            columns = in_db("restore", "mysql", "-uroot", "--batch", "-e", "SHOW REPLICA STATUS",
                            capture_output=True, text=True).stdout.splitlines()
            status = dict(zip(columns[0].split("\t"), columns[1].split("\t")))
            if status["Last_SQL_Errno"] != "0" or status["Last_IO_Errno"] != "0":
                raise RuntimeError("binlog 应用失败 " + status["Last_SQL_Errno"] +
                                   "/" + status["Last_IO_Errno"])
            if (status["Replica_SQL_Running"] == "No" and
                status["Relay_Source_Log_File"] == filename and
                int(status["Exec_Source_Log_Pos"]) == end):
                break
            if time.monotonic() >= deadline:
                raise RuntimeError("binlog 未应用到指定提交边界")
            time.sleep(0.25)
        sql("restore", "STOP REPLICA; RESET REPLICA ALL")
        restored = sql("restore", "SELECT space_id,owner_epoch,IFNULL(rollout_note,'old')"
                       " FROM space_guard ORDER BY space_id")
        if restored != "101\t1\told\n102\t1\tprepared":
            raise RuntimeError(f"恢复库的代次、兼容字段或提交边界不符：{restored}")
        if (purchase("restore", "QUERY_BUY", 701) != bought or
                purchase("restore", "QUERY_BUY", 702)["code"] != "not_found" or
                purchase("restore", "BUY", 701) != bought or
                sql("restore", "SELECT COUNT(*) FROM actors.asset_ledger") != "2"):
            raise RuntimeError("恢复库中交易终态、幂等流水或恢复边界不符")
        print(f"恢复原交易 {bought['op']}，保留购买 701，排除购买 702", flush=True)
        print(f"恢复完成 {filename}:{start}..{end}，保留 101、102，排除后续提交 103",
              flush=True)


if __name__ == "__main__":
    main()
