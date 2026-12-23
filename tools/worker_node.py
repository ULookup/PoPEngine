"""监督本节点直接启动的服务进程，向目录登记预热完成的 Worker 和实际退出证据。"""

import argparse
from contextlib import contextmanager
import os
from pathlib import Path
import queue
import re
import signal
import subprocess
import threading
import time

from cluster.control import Cluster
from cluster_observe import observe_worker_line, start_observability


def runtime_environment():
    """节点代理保留协调权限，带会话的 Worker 只经 Platform 访问持久业务。"""
    secrets = ("POP_DB_", "POP_AUTH_MYSQL_", "POP_PLAYER_MYSQL_",
               "POP_AUTH_REDIS_", "POP_DATA_SECRET", "POP_ASSET_AMQP_",
               "POP_SEASON_AMQP_", "AWS_ACCESS_KEY_", "AWS_SECRET_ACCESS_",
               "AWS_SESSION_TOKEN", "MYSQL_PWD")
    return {k: v for k, v in os.environ.items() if not k.startswith(secrets)}


@contextmanager
def supervised(binary, config, role, *, runtime_only=False):
    """从受管子进程的就绪日志读取其启动 UUID，转发日志并在退出时回收子进程。"""
    env = runtime_environment() if runtime_only else None
    child = subprocess.Popen([binary, "--config", config], stdout=subprocess.PIPE, env=env,
                             text=True, bufsize=1)
    ready = queue.Queue()
    pattern = re.compile(rf"^role={role} (?:worker_)?instance_id=([0-9a-f-]{{36}}) event=ready$")

    def forward():
        for line in child.stdout:
            print(line.rstrip(), flush=True)
            observe_worker_line(line)
            match = pattern.fullmatch(line.rstrip())
            if match:
                ready.put(match[1])
        ready.put(None)

    thread = threading.Thread(target=forward, daemon=True)
    thread.start()
    try:
        instance = ready.get(timeout=30)
        if instance is None:
            raise RuntimeError("service exited before ready")
        yield child, instance
    finally:
        if child.poll() is None:
            child.terminate()
            try:
                child.wait(timeout=15)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
        thread.join(timeout=2)
        child.stdout.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ("worker", "config", "endpoint", "artifact"):
        parser.add_argument("--" + arg, required=True)
    parser.add_argument("--scene-endpoint", help="供网关投递输入和复制查询的实时地址")
    parser.add_argument("--attach-endpoint", help="供 Player 安装绑定的 Scene RPC 地址")
    parser.add_argument("--player-endpoint", help="承载此角色分片的 Player RPC 地址")
    args = parser.parse_args()
    stopping = threading.Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: stopping.set())
    start_observability("game_worker")
    marker = os.environ.get("POP_WORKER_READY_FILE")
    ready_file = Path(marker) if marker else None
    if ready_file:
        ready_file.unlink(missing_ok=True)
    cluster = Cluster()
    with supervised(args.worker, args.config, "game_worker",
                    runtime_only=bool(args.player_endpoint)) as (child, instance):
        descriptor = dict(instance=instance, endpoint=args.endpoint,
                          artifact=args.artifact)
        if args.player_endpoint:
            descriptor.update(player=args.player_endpoint,
                              player_shard=int(os.environ.get("POP_ASSET_PLAYER_SHARD", "0")))
        if args.attach_endpoint:
            descriptor["attach"] = args.attach_endpoint
        if args.scene_endpoint:
            descriptor["scene"] = args.scene_endpoint
        try:
            while child.poll() is None and not stopping.is_set():
                try:
                    cluster.register(instance, descriptor)
                    if ready_file and not ready_file.exists():
                        temporary = ready_file.with_suffix(".tmp")
                        temporary.write_text(instance, encoding="ascii")
                        temporary.replace(ready_file)
                    print(f"event=worker_registered instance={instance}", flush=True)
                except Exception as error:
                    if ready_file:
                        ready_file.unlink(missing_ok=True)
                    print(f"event=registration_failed reason={error}", flush=True)
                try:
                    child.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    pass
        finally:
            if ready_file:
                ready_file.unlink(missing_ok=True)
            if child.poll() is None:
                child.terminate()
                try:
                    child.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    child.kill()
            code = child.wait()
            # 证明只由 waitpid 的完成分支产生。代理本身丢失时留待运维隔离。
            for attempt in range(5):
                try:
                    cluster.record_exit(instance, dict(descriptor, returncode=code))
                    break
                except Exception:
                    if attempt == 4:
                        raise
                    time.sleep(1)
            print(f"event=worker_exit_proven instance={instance} returncode={code}",
                  flush=True)
        return 0 if stopping.is_set() else (code if code >= 0 else 128 - code)


if __name__ == "__main__":
    raise SystemExit(main())
