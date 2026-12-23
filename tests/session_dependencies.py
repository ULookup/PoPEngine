"""为双账号接入验收安装隔离的账号、角色和世界数据，并启动真实 Redis Cluster。"""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import secrets
import subprocess
from unittest.mock import patch

from cluster_fixture import isolated_world
from data_recovery import retry

ROOT = Path(__file__).resolve().parents[1]


@contextmanager
def session_dependencies(build, root, *, world_override=None, cache_override=None):
    """创建独占世界和缓存，可分别指定本次实例的 Compose 覆盖文件。"""
    with isolated_world(build / "cluster_store", world_override=world_override):
        project = os.environ["POP_WORLD"]
        world = ["docker", "compose", "-p", project, "-f", str(ROOT / "deploy/compose.yaml")]
        if world_override is not None:
            world.extend(["-f", str(world_override)])
        secret = secrets.token_hex(24)
        (root / "redis.conf").write_text(
            "bind 0.0.0.0\ncluster-enabled yes\ncluster-node-timeout 3000\n"
            f"requirepass {secret}\nmasterauth {secret}\n"
        )
        cache = ["docker", "compose", "-p", project + "-cache", "-f",
                 str(ROOT / "deploy/compose.data.yaml")]

        def sql(statement):
            """仅在该 Compose 项目的 MySQL 容器内安装或观察本次测试数据。"""
            return subprocess.run(
                [*world, "exec", "-T", "-w", "/opt/pop", "-e", "MYSQL_PWD",
                 "mysql", "mysql", "-uroot", "-N", "-B", "pop_world"],
                env=dict(os.environ, MYSQL_PWD=os.environ["POP_DB_ROOT_PASSWORD"]),
                input=statement, text=True, capture_output=True,
                check=True, timeout=12,
            ).stdout.strip()

        def redis(*args):
            """通过本轮容器的 ACL 执行验收检查，返回文本响应。"""
            return subprocess.run(
                [*cache, "exec", "-T", "redis-a", "redis-cli", "-c", "--raw", *args],
                check=True, capture_output=True, text=True, timeout=8,
            ).stdout.rstrip("\n")

        if cache_override is not None:
            cache.extend(["-f", str(cache_override)])
        env = dict(POP_DATA_SECRET=secret, POP_LOCAL_DIR=str(root))
        for domain in ("AUTH", "PLAYER"):
            for key in ("HOST", "PORT", "USER", "PASSWORD"):
                env[f"POP_{domain}_MYSQL_{key}"] = os.environ["POP_DB_" + key]
            env[f"POP_{domain}_MYSQL_DATABASE"] = "phase6_" + domain.lower()
        with patch.dict(os.environ, env):
            try:
                subprocess.run([*cache, "up", "-d", "--wait", "redis-a", "redis-b", "redis-c"],
                               check=True, capture_output=True, timeout=90)
                subprocess.run([*cache, "run", "--rm", "redis-slots"],
                               check=True, capture_output=True, timeout=60)
                retry("认证缓存分配槽位", lambda: "cluster_state:ok" in redis("CLUSTER", "INFO"))
                container = subprocess.check_output([*cache, "ps", "-q", "redis-a"], text=True).strip()
                network = subprocess.check_output(["docker", "inspect", "-f",
                    "{{json .NetworkSettings.Networks}}", container], text=True)
                address = next(iter(json.loads(network).values()))["IPAddress"]
                sql("CREATE DATABASE phase6_auth; CREATE DATABASE phase6_player;"
                    "GRANT ALL ON phase6_auth.* TO 'pop'@'%';"
                    "GRANT ALL ON phase6_player.* TO 'pop'@'%';")
                sql("USE phase6_auth;\nSOURCE storage/auth.sql\n"
                    "USE phase6_player;\nSOURCE storage/player.sql\n"
                    "USE pop_world;\nSOURCE storage/admission.sql\n")
                with patch.dict(os.environ, POP_AUTH_REDIS_HOST=address,
                                POP_AUTH_REDIS_PASSWORD=secret, POP_AUTH_REGION="phase6"):
                    yield sql, redis
            finally:
                subprocess.run([*cache, "down", "--volumes", "--remove-orphans"],
                               check=True, capture_output=True, timeout=45)
