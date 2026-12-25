"""在隔离的持久服务上通过正式节点代理和控制入口验证跨 Worker 交接与宕机接管。"""

from collections import deque
from contextlib import ExitStack, contextmanager
from http.server import BaseHTTPRequestHandler, HTTPServer
import base64
import json
import os
from pathlib import Path
import secrets
import signal
import subprocess
import sys
import tempfile
import threading
from unittest.mock import patch

from network_fixture import connect, framed, free_port, issue_certificates
from process_lifecycle import worker_config
from realtime_integration import BINDING, Protocol, SPACE, expect, read_receipt, require, tls_files
from replication_integration import Observer

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from cluster.control import Cluster


class Service:
    """保留有界的实际进程输出，用明确事件同步故障注入与验收。"""

    def __init__(self, stack, *command):
        self.lines = deque(maxlen=500)
        self.changed = threading.Condition()
        self.child = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                      text=True)
        self.reader = threading.Thread(target=self.collect, daemon=True)
        self.reader.start()
        stack.callback(self.close)

    def collect(self):
        for line in self.child.stdout:
            with self.changed:
                self.lines.append(line.rstrip())
                self.changed.notify_all()
        with self.changed:
            self.changed.notify_all()

    def line(self, fragment, timeout=25):
        with self.changed:
            self.changed.wait_for(
                lambda: any(fragment in line for line in self.lines) or
                self.child.poll() is not None, timeout=timeout)
            for line in self.lines:
                if fragment in line:
                    return line
        raise RuntimeError(f"{fragment!r} was not observed: {list(self.lines)[-15:]}")

    def close(self):
        if self.child.poll() is None:
            self.child.terminate()
            try:
                self.child.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.child.kill()
                self.child.wait()
        self.reader.join(timeout=2)
        self.child.stdout.close()


@contextmanager
def transfer_traces():
    """接收实际代理发出的 OTLP/HTTP 跨进程追踪，按父子跨度核对交接。"""
    spans = {}
    changed = threading.Condition()

    class Collector(BaseHTTPRequestHandler):
        def do_POST(self):
            if self.path != "/v1/traces" or self.headers.get_content_type() != "application/json":
                self.send_error(400)
                return
            message = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            with changed:
                for resource in message["resourceSpans"]:
                    for scope in resource["scopeSpans"]:
                        for span in scope["spans"]:
                            if any(attr["key"] == "transfer_id" and
                                   attr["value"]["stringValue"] == "planned"
                                   for attr in span["attributes"]):
                                spans[span["spanId"]] = span
                changed.notify_all()
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b"{}")

        def log_message(self, *args):
            pass

    def complete():
        for server in spans.values():
            if server["name"] != "worker.freeze" or server["kind"] != 2:
                continue
            client = spans.get(server["parentSpanId"], {})
            root = spans.get(client.get("parentSpanId"), {})
            if client.get("name") != "rpc.freeze" or root.get("name") != "space.transfer":
                continue
            committed = next((s for s in spans.values() if s["name"] == "store.commit"
                              and s.get("parentSpanId") == root["spanId"]), None)
            chain = (root, client, server, committed)
            if committed and all(s["traceId"] == root["traceId"] and
                                 s["status"]["code"] == 1 and
                                 int(s["endTimeUnixNano"]) >= int(s["startTimeUnixNano"])
                                 for s in chain):
                return root["traceId"]
        return None

    def verify():
        with changed:
            trace = changed.wait_for(complete, timeout=8)
            require(trace, f"incomplete planned trace: {[s['name'] for s in spans.values()]}")
            return trace

    with HTTPServer(("127.0.0.1", 0), Collector) as collector:
        thread = threading.Thread(target=collector.serve_forever, daemon=True)
        thread.start()
        endpoint = f"http://127.0.0.1:{collector.server_port}/v1/traces"
        try:
            with patch.dict(os.environ, {"OTEL_EXPORTER_OTLP_TRACES_ENDPOINT": endpoint,
                                         "POP_METRICS_LISTEN": ""}):
                yield verify
        finally:
            collector.shutdown()
            thread.join(timeout=2)


def endpoint():
    return {"host": "127.0.0.1", "port": free_port()}


def worker(stack, root, build, label):
    """两个已预热的地图共用实际 Scene 分片；实例身份取自每次进程启动。"""
    admin, scene = endpoint(), endpoint()
    spawns = [dict(entity_id=83, entity_generation=7, session_epoch=2, x=2, y=0, z=6)]
    fixtures = build / "tests/fixtures/scene"
    map_config = dict(map_file=str(fixtures / "courtyard.map.yaml"),
                      rules_file=str(fixtures / "movement.lua"),
                      rule_config_file=str(fixtures / "movement.pb"),
                      view_radius_meters=3, entities=spawns)
    config = worker_config([dict(space_id=i, scene_shard=0, scene=map_config)
                            for i in (SPACE, SPACE + 1)])
    base_rules = {key: map_config[key] for key in ("rules_file", "rule_config_file")}
    config["cluster"] = dict(rpc=admin, tls=tls_files(root, "worker", "coordinator"),
                             artifact=label, releases={"first": base_rules, "second": {
                                 "rules_file": str(fixtures / "second_space.lua"),
                                 "rule_config_file": str(fixtures / "second_space.pb")}})
    config["network"] = dict(scene=scene, tls=tls_files(root, "worker", "gateway"),
                             isolated_fixture=BINDING)
    path = root / (label + ".yaml")
    path.write_text(json.dumps(config))
    service = Service(stack, sys.executable, "-B", ROOT / "tools/worker_node.py",
                      "--worker", build / "game_worker", "--config", path,
                      "--artifact", label, "--endpoint", f"127.0.0.1:{admin['port']}",
                      "--scene-endpoint", f"127.0.0.1:{scene['port']}")
    instance = service.line("event=worker_registered").split("instance=")[1]
    return service, instance


def exercise(root, build, compiler):
    issue_certificates(root, ["worker", "gateway", "localhost", "coordinator"])
    os.environ.update(POP_CLUSTER_STORE=str(build / "cluster_store"),
                      POP_CLUSTER_WORKER=str(build / "cluster_worker"),
                      POP_CLUSTER_CA=str(root / "ca.crt"),
                      POP_CLUSTER_CERT=str(root / "coordinator.crt"),
                      POP_CLUSTER_KEY=str(root / "coordinator.key"),
                      POP_CLUSTER_SERVER_NAME="worker")
    store = Cluster()
    protocol = Protocol(compiler)
    with ExitStack() as stack:
        verify_trace = stack.enter_context(transfer_traces())
        source, first = worker(stack, root, build, "v1")
        target, second = worker(stack, root, build, "v2")
        control = root / "control.sock"
        ctl = [sys.executable, "-B", ROOT / "tools/space_manager.py", "--socket", control]
        coordinator = Service(stack, *ctl, "serve", "--control", build / "control",
                              "--config", ROOT / "configs/control.yaml")
        holder = json.loads(coordinator.line("coordinator_ready"))["instance"]

        def command(*args, reject=False):
            out = subprocess.run([*ctl, *map(str, args)], capture_output=True,
                                 text=True, timeout=40)
            require(bool(out.returncode) == reject, f"{args} {out.stderr} {out.stdout}")
            return out.stderr if reject else json.loads(out.stdout)

        def inspect(instance, action, epoch, space=SPACE, reject=False, **fields):
            request = dict(instance=instance, action=action, epoch=epoch, space=space, **fields)
            response = subprocess.run([build / "cluster_worker", store.worker(instance)["endpoint"]],
                                      input=json.dumps(request), text=True, capture_output=True,
                                      timeout=8)
            require(bool(response.returncode) == reject, f"{action}: {response.stderr}")
            return response.stderr if reject else json.loads(response.stdout)

        # 同一 CA 的合法协调证书也不能让尚未分配的目标自行取得写权。
        denied = inspect(second, "ACTIVATE", 1, reject=True)
        require("owner" in denied.lower(), f"standby activation ignored durable placement: {denied}")
        command("place", SPACE, first)
        command("place", SPACE + 1, first)
        # 暂停真实目标进程，将另一场交接固定在最终冻结已落库、提交尚未发生的边界。
        children = Path(f"/proc/{target.child.pid}/task/{target.child.pid}/children")
        worker_pids = [int(pid) for pid in children.read_text().split()
                       if Path(f"/proc/{pid}/exe").resolve() == build / "game_worker"]
        require(len(worker_pids) == 1, f"expected one supervised worker, got {worker_pids}")
        victim = worker_pids[0]
        other_space, cancelled_id = SPACE + 1, "cancelled-copy"
        os.kill(victim, signal.SIGSTOP)
        try:
            store.begin(holder, store.acquire(holder), other_space, first, 1, second, cancelled_id)
            store.copying(holder, store.acquire(holder), cancelled_id)
            frozen = inspect(first, "FREEZE", 1, other_space, operation=cancelled_id)
            tick = int(frozen["tick"])
            digest = store.save(other_space, first, 1, tick,
                                base64.b64decode(frozen["checkpoint"], validate=True))
            evidence = dict(kind="frozen", detail=cancelled_id, instance=first,
                            space=other_space, epoch=1)
            store.frozen(holder, store.acquire(holder), cancelled_id, first, 1, tick,
                         digest, evidence)
            require(command("cancel", cancelled_id)["state"] == "CANCELLED",
                    "frozen transfer did not persist cancellation")
            delayed = inspect(first, "FREEZE", 1, other_space, operation=cancelled_id, reject=True)
            require("check_freeze" in delayed, f"late freeze escaped its transfer: {delayed}")
            require(command("checkpoint", other_space)["tick"] > tick and
                    store.owner(other_space)["instance"] == first, "cancelled source failed to resume")
        finally:
            os.kill(victim, signal.SIGCONT)
        ingress = endpoint()
        token = secrets.token_bytes(32)
        token_file = root / "fixture.key"
        token_file.write_bytes(token)
        template = root / "gateway-template.json"
        template.write_text(json.dumps({
            "role": "gateway", "log_entries": 256, "network": {
                "ingress": ingress, "tls": tls_files(root, "gateway", "worker"),
                "public_tls": tls_files(root, "localhost", "worker"),
                "isolated_fixture": dict(BINDING, token_file=str(token_file))}}))
        gateway = Service(stack, sys.executable, "-B", ROOT / "tests/fixtures/cluster/sample_gateway.py",
                          "--gateway", build / "gateway", "--config", template)
        gateway.line(f"event=route_ready space={SPACE} epoch=1")
        with connect(root, ingress["port"], "localhost") as stream:
            observer = Observer(stream, token, protocol)
            observer.poll()
            observer.move(b"x")
            observer.move(b"0")
            # 交接后重送原始帧，保留其完整方向、输入序号和命令时刻。
            previous_input = observer.last_input
            observer.poll()
            position = observer.receiver.positions[83]
        checkpoint = command("checkpoint", SPACE)
        release = command("release", SPACE, "second", "release-sample")
        require(release["config"] == 12 and not store.active_release(SPACE + 1),
                f"rule release escaped Space: {release}")
        transfer = command("move", SPACE, second, "planned")
        require(transfer["state"] == "ACTIVATED" and transfer["new_epoch"] == 2 and
                transfer["evidence"]["kind"] == "frozen", f"bad handoff {transfer}")
        require(command("move", SPACE, second, "planned") == transfer,
                "retry changed a completed handoff")
        command("cancel", "planned", reject=True)
        try:
            store.save(SPACE, first, 1, transfer["tick"], store.load(transfer["digest"]))
        except RuntimeError as error:
            require("fenced" in str(error), f"unexpected stale writer result: {error}")
        else:
            raise RuntimeError("old worker committed a checkpoint")
        gateway_route = gateway.line(f"event=route_ready space={SPACE} epoch=2")
        with connect(root, ingress["port"], "localhost") as stream:
            observer = Observer(stream, token, protocol)
            blocks = observer.poll()
            require(blocks[83]["kind"] == "BLOCK_BASELINE" and
                    observer.receiver.positions[83] == position, "cutover lost the final pose")
            stream.sendall(framed(previous_input))
            expect(read_receipt(stream, protocol), 2, "STALE")
            observer.sequence = 2
            observer.move(b"0")
            previous_input = observer.last_input

        require(command("drain", first)["draining"], "worker did not enter drain")
        command("move", SPACE + 1, second, "evacuate")
        require(not command("drain", first).get("serving"), "drain retained a live space")
        source.close()
        successor, third = worker(stack, root, build, "v3")
        saved = command("checkpoint", SPACE)
        candidate = inspect(second, "VALIDATE_RULES", 2, package="first")
        # 节点代理仍在运行，可区分子进程挂起与已确认的退出。
        os.kill(victim, signal.SIGSTOP)
        try:
            # 注入“发布决定已提交、安装 RPC 尚未到达”的边界。两端仍使用正式接口。
            decision = store.release(holder, store.acquire(holder), SPACE, second, 2,
                                     "after-checkpoint", int(candidate["ruleset"]),
                                     int(candidate["config"]), "first")
            command("move", SPACE, third, "takeover", reject=True)
            require(store.owner(SPACE)["instance"] == second and not store.exit_proof(second),
                    "heartbeat failure granted new authority")
        finally:
            os.kill(victim, signal.SIGKILL)
        target.line("event=worker_exit_proven")
        recovered = command("move", SPACE, third, "takeover")
        require(recovered["new_epoch"] == 3 and recovered["tick"] >= saved["tick"] and
                recovered["evidence"]["kind"] == "process-exit", f"bad recovery {recovered}")
        require(command("transfer", "takeover") == recovered, "lost final transfer lookup")
        installed = inspect(third, "CHECKPOINT", 3)
        require(int(installed["decisionSeq"]) == decision["decision_seq"] and
                int(installed["config"]) == 1, "release after checkpoint was not replayed")
        gateway.line(f"event=route_ready space={SPACE} epoch=3")
        with connect(root, ingress["port"], "localhost") as stream:
            observer = Observer(stream, token, protocol)
            require(observer.poll()[83]["kind"] == "BLOCK_BASELINE",
                    "fault recovery did not rebuild observer baseline")
            stream.sendall(framed(previous_input))
            expect(read_receipt(stream, protocol), 3, "STALE")
            observer.sequence = 3
            observer.move(b"0")
        trace = verify_trace()
        require(f"transfer_id=planned trace_id={trace}" in gateway_route,
                "gateway published a route without the corresponding worker handoff trace")
        print(f"trace={trace} space={SPACE} checkpoint={checkpoint['tick']} transfer=planned "
              f"cutover={transfer['tick']} transfer=takeover recovered={recovered['tick']} "
              f"epochs=1,2,3 artifact=v3 cancelled_space={other_space} resumed_from={tick}", flush=True)


if __name__ == "__main__":
    from cluster_fixture import isolated_world
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        with isolated_world(Path(sys.argv[1]).resolve() / "cluster_store"):
            exercise(root, Path(sys.argv[1]).resolve(), sys.argv[2])
