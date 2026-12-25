"""用两个隔离观察者经正式 Gateway 和 Scene 验收实体生命周期、位姿与基线恢复。"""

import ast
from contextlib import ExitStack
import json
from pathlib import Path
import secrets
import struct
import sys
import tempfile
import time

from network_fixture import (
    connect, framed, free_port, issue_certificates, quoted, read_exact,
    quic_session, running_role,
)
from process_lifecycle import worker_config
from realtime_integration import BINDING, Protocol, SPACE, SceneClock, read_receipt, require, tls_files


class Receiver:
    """按实体保存展示状态、基线和可见代次，单块缺少依赖时要求重建。"""

    def __init__(self):
        self.positions = {}
        self.bases = {}
        self.watermarks = {}
        self.feedback = {}
        self.pending = {}

    def apply(self, block):
        """处理完整的单实体复制块。迟到的其他块不影响本块安装。"""
        entity = int(block["entity_id"])
        generation = int(block["entity_generation"])
        visibility = int(block["visibility_seq"])
        snapshot = int(block["snapshot_id"])
        current = (generation, visibility, snapshot)
        previous = self.watermarks.get(entity, (0, 0, 0))
        if current < previous:
            return
        kind = block["kind"]
        xyz = tuple(float(block.get(axis, 0)) for axis in ("x", "y", "z"))
        ack = (visibility, snapshot, False)
        if kind == "BLOCK_REMOVE":
            self.positions.pop(entity, None)
            self.bases.pop(entity, None)
            self.pending.pop(entity, None)
            self.feedback[entity] = ack
        elif kind == "BLOCK_BASELINE":
            self.positions[entity] = xyz
            self.bases[entity] = (generation, visibility, snapshot, xyz)
            self.feedback[entity] = ack
        elif kind == "BLOCK_DELTA":
            baseline = int(block["baseline_id"])
            base = self.bases.get(entity)
            if base is None or base[:3] != (generation, visibility, baseline):
                # 单实体最多暂存一个最新包，全连接有界。溢出同样走重建。
                if entity in self.pending or len(self.pending) < 256:
                    old = self.pending.get(entity)
                    if not old or int(old["snapshot_id"]) < snapshot:
                        self.pending[entity] = block
                self.feedback[entity] = (visibility, baseline, True)
                return
            self.positions[entity] = tuple(a + b for a, b in zip(base[3], xyz))
        else:
            raise RuntimeError(f"未知的块类型 {kind}")
        self.watermarks[entity] = current
        if kind == "BLOCK_BASELINE" and entity in self.pending:
            pending = self.pending.pop(entity)
            if int(pending["baseline_id"]) == snapshot:
                self.apply(pending)


class Observer:
    """持有真实 TLS 连接和无界面接收器，通过请求号关联无序独立的实体块。"""

    def __init__(self, sock, token, protocol):
        self.sock = sock
        self.token = token
        self.protocol = protocol
        self.receiver = Receiver()
        self.query = 0
        self.sequence = 0
        self.clock = SceneClock()
        self.last_input = None

    def move(self, direction):
        """经真实网关提交完整控制状态并等待权威 Tick 的回执。"""
        self.sequence += 1
        self.last_input = self.protocol.sample(self.sequence, self.token, self.clock, direction)
        self.sock.sendall(framed(self.last_input))
        receipt = read_receipt(self.sock, self.protocol)
        require(receipt.get("status") == "APPLIED", f"移动失败 {receipt}")
        self.clock.observe(receipt["server_tick"])
        return int(receipt["server_tick"])

    def read(self):
        """读取一个大小有界的实际信封并核对类型、长度与原请求。"""
        length, = struct.unpack("!I", read_exact(self.sock, 4))
        require(0 < length <= 65536, f"复制帧大小错误 {length}")
        return self.decode(read_exact(self.sock, length), self.query)

    def decode(self, data, query):
        """解码兼容流和 QUIC 可靠流共用的独立实体帧。"""
        env = self.protocol.decode("Envelope", data)
        require(env["message_type"] == "REPLICA_BLOCK", f"复制帧类型错误 {env}")
        payload = ast.literal_eval("b" + env["payload"])
        require(int(env["payload_length"]) == len(payload), "复制载荷长度错误")
        block = self.protocol.decode("ReplicaBlock", payload)
        require(int(block["query_id"]) == query, f"请求号失配 {block}")
        return block

    def poll(self, install=True, token=None):
        """在一份独立查询中回送各块反馈，并读取该采样包含的全部独立帧。"""
        deadline = time.monotonic() + 5
        while True:
            self.query += 1
            parts = [
                f"fixture_token: {quoted(self.token if token is None else token)}",
                f"query_id: {self.query}",
            ]
            for entity, (visibility, snapshot, rebuild) in self.receiver.feedback.items():
                parts.append(
                    f"feedback {{ entity_id: {entity} visibility_seq: {visibility} "
                    f"snapshot_id: {snapshot} rebuild: {str(rebuild).lower()} }}"
                )
            frame = self.protocol.envelope(
                "SampleReplicaPoll", "SAMPLE_REPLICA_POLL", " ".join(parts),
            )
            self.sock.sendall(framed(frame))
            first = self.read()
            if first.get("status", "STATE_UNKNOWN") != "STATE_BUSY":
                break
            require(time.monotonic() < deadline, f"状态连接持续繁忙 {first}")
        if token is not None:
            require(first.get("status") == "STATE_REJECTED", "错误身份读取了视野")
            return {}
        require(first.get("status") == "STATE_AVAILABLE", f"视野读取失败 {first}")
        require(int(first["space_id"]) == SPACE, f"视野来自错误的 Space {first}")
        self.clock.observe(first["server_tick"])
        self.receiver.feedback.clear()
        count = int(first.get("block_count", 0))
        blocks = [first] + [self.read() for _ in range(count - 1)] if count else []
        by_entity = {int(block["entity_id"]): block for block in blocks}
        require(len(by_entity) == count, f"复制块重复 {blocks}")
        for block in reversed(blocks):
            require(block["server_tick"] == first["server_tick"], "采样 Tick 不一致")
            if install:
                self.receiver.apply(block)
        return by_entity


def check_observers(a, b, root, port, quic_driver):
    """安装两个视野，移动、丢失基线、移出再进入，并重放旧的网络实体块。"""
    a.poll(token=b.token)
    initial = a.poll()
    require(a.receiver.positions == {83: (1, 0, 1), 84: (3, 0, 1)},
            f"首个视野 {a.receiver.positions}")
    independent = b.poll()
    require(all(x["kind"] == "BLOCK_BASELINE" for x in independent.values()),
            "第二个观察者未独立建立基线")

    ack = a.receiver.feedback.pop(84)
    a_partial = a.poll()
    b_full = b.poll()
    require(a_partial[83]["kind"] == b_full[84]["kind"] == "BLOCK_DELTA",
            "独立块的基线确认没有生效")
    require(a_partial[84]["kind"] == "BLOCK_BASELINE" and
            a_partial[84]["snapshot_id"] == initial[84]["snapshot_id"],
            "另一个实体或观察者的确认提前解锁了增量")
    a.receiver.feedback[84] = ack

    # 同一网关、同一身份也按物理观察连接分配独立的安装水位。
    with connect(root, port, "localhost") as stream:
        newcomer = Observer(stream, a.token, a.protocol)
        fresh = newcomer.poll()
        require(fresh[83]["kind"] == fresh[84]["kind"] == "BLOCK_BASELINE",
                f"新连接继承了既有连接的增量水位 {fresh}")
    require(a.poll()[83]["kind"] == "BLOCK_DELTA", "新连接破坏原观察者的基线")

    # 保留呈现状态，只丢失解码依赖，随后向该接收器交付真实的移动增量。
    del b.receiver.bases[84]
    position = b.receiver.positions[84]
    move_tick = b.move(b"x")
    deadline = time.monotonic() + 5
    while True:
        motion = b.poll(install=False)[84]
        if float(motion.get("x", 0)) > 0:
            break
        require(time.monotonic() < deadline, f"移动未产生跨 Tick 位姿 {motion}")
    require(int(motion["server_tick"]) >= move_tick, "位姿早于权威输入")
    b.receiver.apply(motion)
    require(b.receiver.positions[84] == position and b.receiver.feedback[84][2],
            "未知基线破坏已安装状态或未触发重建")
    old_rebuild = b.receiver.feedback[84]
    rebuilt = b.poll()[84]
    require(rebuilt["kind"] == "BLOCK_BASELINE" and
            int(rebuilt["snapshot_id"]) > int(motion["baseline_id"]) and
            b.receiver.positions[84][0] > position[0], f"重建错误 {rebuilt}")
    resumed = b.poll()[84]
    require(resumed["kind"] == "BLOCK_DELTA" and
            resumed["baseline_id"] == rebuilt["snapshot_id"], "重建后增量未恢复")
    b.receiver.feedback[84] = old_rebuild
    delayed = b.poll()[84]
    require(delayed["kind"] == "BLOCK_DELTA" and
            delayed["baseline_id"] == rebuilt["snapshot_id"],
            "迟到的旧重建请求撤销了已安装的新基线")

    deadline = time.monotonic() + 6
    while 84 in a.receiver.positions:
        b.move(b"x")
        departing = a.poll()
        require(time.monotonic() < deadline, f"另一观察者仍能看到远处实体 {departing}")
    b.move(b"0")
    require(departing[84]["kind"] == "BLOCK_REMOVE" and
            84 in b.receiver.positions, "可见移除错误地作用于另一观察者")
    # 此时 A 只有自控实体可见。新 QUIC 连接只应收到一帧可靠完整基线。
    query = 119
    frame = a.protocol.envelope("SampleReplicaPoll", "SAMPLE_REPLICA_POLL", (
        f"fixture_token: {quoted(a.token)} query_id: {query}"
    ))
    with quic_session(quic_driver, port, root / "ca.crt") as peer:
        peer.send(b"S", frame)
        channel, reply = peer.read()
        quic_base = a.decode(reply, query)
        require(channel == b"S" and quic_base["kind"] == "BLOCK_BASELINE" and
                quic_base["entity_id"] == "83" and quic_base["block_count"] == "1",
                f"QUIC 新连接的可靠基线错误 {quic_base}")
        # 数据报与可靠通道属于同一会话，确认该基线后应输出位姿增量。
        query += 1
        ack_frame = a.protocol.envelope("SampleReplicaPoll", "SAMPLE_REPLICA_POLL", (
            f"fixture_token: {quoted(a.token)} query_id: {query} feedback {{ "
            f"entity_id: 83 visibility_seq: {quic_base['visibility_seq']} "
            f"snapshot_id: {quic_base['snapshot_id']} }}"
        ))
        peer.send(b"D", ack_frame)
        channel, reply = peer.read()
        delta = a.decode(reply, query)
        require(channel == b"D" and delta.get("kind") == "BLOCK_DELTA" and
                delta["baseline_id"] == quic_base["snapshot_id"],
                f"同一 QUIC 连接的两种通道没有共享基线水位 {delta}")
    a.receiver.apply(initial[84])
    require(84 not in a.receiver.positions, "迟到的创建复活已移除实体")

    deadline = time.monotonic() + 6
    while 84 not in a.receiver.positions:
        b.move(b"X")
        entering = a.poll()
        require(time.monotonic() < deadline, f"实体未重新进入视野 {entering}")
    b.move(b"0")
    create = entering[84]
    require(create["kind"] == "BLOCK_BASELINE" and
            int(create["visibility_seq"]) > int(departing[84]["visibility_seq"]),
            f"再次进入复用了旧的可见代次 {create}")
    installed = a.receiver.positions[84]
    a.receiver.apply(departing[84])
    a.receiver.apply({**create, "entity_generation": "6",
                      "snapshot_id": "99999", "x": "999"})
    require(a.receiver.positions.get(84) == installed, "迟到的旧代次改写了新实体")
    print(f"space={SPACE} move_tick={move_tick} rebuild={rebuilt['snapshot_id']} "
          f"remove_tick={departing[84]['server_tick']} reenter_tick={create['server_tick']}")


def run(root, worker, gateway, compiler, quic_driver):
    """以两个隔离身份启动真实 Gateway，均通过独立状态连接读取同一 Worker。"""
    fixtures = worker.parent / "tests/fixtures/scene"
    issue_certificates(root, ["localhost", "gateway", "worker"])
    scene = {"host": "127.0.0.1", "port": free_port()}
    entities = [
        {"entity_id": entity, "entity_generation": 7, "session_epoch": 2,
         "x": x, "y": 0, "z": 1}
        for entity, x in ((83, 1), (84, 3))
    ]
    config = worker_config([{
        "space_id": SPACE, "scene_shard": 0, "scene": {
            "map_file": str(fixtures / "courtyard.map.yaml"),
            "rules_file": str(fixtures / "movement.lua"),
            "rule_config_file": str(fixtures / "movement.pb"),
            "view_radius_meters": 3, "entities": entities,
        },
    }])
    config["network"] = {"scene": scene, "tls": tls_files(root, "worker", "gateway")}
    worker_file = root / "worker.yaml"
    worker_file.write_text(json.dumps(config))
    protocol = Protocol(compiler)
    with ExitStack() as stack:
        ready = stack.enter_context(running_role(worker, worker_file))
        instance = dict(part.split("=", 1) for part in ready.split() if "=" in part)
        observers = []
        ports = []
        for entity in (83, 84):
            token = secrets.token_bytes(32)
            token_file = root / f"{entity}.token"
            token_file.write_bytes(token)
            ingress = {"host": "127.0.0.1", "port": free_port()}
            ports.append(ingress["port"])
            gateway_file = root / f"{entity}.yaml"
            gateway_file.write_text(json.dumps({
                "role": "gateway", "log_entries": 128, "network": {
                    "ingress": ingress, "scene": scene,
                    "tls": tls_files(root, "gateway", "worker"),
                    "public_tls": {"key": str(root / "localhost.key"),
                                   "certificate": str(root / "localhost.crt")},
                    "isolated_fixture": {
                        **BINDING, "entity_id": entity, "token_file": str(token_file),
                        "worker_instance_id": instance["worker_instance_id"],
                    },
                },
            }))
            stack.enter_context(running_role(gateway, gateway_file))
            stream = stack.enter_context(connect(root, ingress["port"], "localhost"))
            observers.append(Observer(stream, token, protocol))
        check_observers(*observers, root, ports[0], quic_driver)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as temporary:
        run(Path(temporary), *map(Path, sys.argv[1:]))
