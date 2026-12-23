"""在随机命名的隔离 Compose 项目中启动世界主库、etcd 和对象存储。"""

from contextlib import contextmanager
import os
from pathlib import Path
import secrets
import subprocess
import uuid
from unittest.mock import patch


@contextmanager
def isolated_world(cluster_store, *, world_override=None):
    """使用独占数据卷和随机回环端口，允许调用方指定本实例的网络和挂载。"""
    repo = Path(__file__).resolve().parents[1]
    project = "pop5-" + uuid.uuid4().hex[:12]
    secrets_env = dict(POP_DB_PASSWORD=secrets.token_hex(24),
                       POP_DB_ROOT_PASSWORD=secrets.token_hex(24),
                       POP_S3_SECRET=secrets.token_hex(24))
    with patch.dict(os.environ, secrets_env):
        compose = ["docker", "compose", "--project-name", project, "-f",
                   str(repo / "deploy/compose.yaml")]

        def run(*args, **kwargs):
            return subprocess.run([*compose, *args], check=True, timeout=135,
                                  text=True, **kwargs)

        if world_override is not None:
            compose.extend(["-f", str(world_override)])

        def port(service, number):
            line = run("port", service, str(number), capture_output=True).stdout.strip()
            host, port_number = line.rsplit(":", 1)
            if host != "127.0.0.1":
                raise RuntimeError("expected isolated loopback endpoint")
            return port_number

        try:
            run("up", "-d", "--wait", "--wait-timeout", "90", "mysql", "etcd", "minio")
            s3 = "http://127.0.0.1:" + port("minio", 9000)
            env = dict(POP_WORLD=project, POP_DB_HOST="127.0.0.1",
                       POP_DB_PORT=port("mysql", 3306), POP_DB_NAME="pop_world",
                       POP_DB_USER="pop", POP_ETCD_ENDPOINT="http://127.0.0.1:" + port("etcd", 2379),
                       POP_S3_ENDPOINT=s3, POP_S3_BUCKET="pop-checkpoints",
                       AWS_ACCESS_KEY_ID="popengine",
                       AWS_SECRET_ACCESS_KEY=os.environ["POP_S3_SECRET"],
                       AWS_REGION="us-east-1", AWS_EC2_METADATA_DISABLED="true")
            with patch.dict(os.environ, env):
                subprocess.run([cluster_store, "s3", "init"], stdin=subprocess.DEVNULL,
                               check=True, timeout=15)
                yield
        finally:
            run("down", "--volumes", "--remove-orphans", "--timeout", "5")
