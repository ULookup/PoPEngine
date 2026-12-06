"""在正式双客户端上验证主动复制、瞄准升档和生效前送达的可靠预警。"""

from math import dist
import time

from combat_client import action
from realtime_integration import require


class StreamReceiver:
    """在一个物理连接上安装自主推送的复制块，可靠反馈与数据可以交错。"""

    def __init__(self, client):
        self.client = client
        self.query = 800
        self.focus = None
        self.poses = {}
        self.warnings = []
        self.acks = set()
        self.server_tick = 0
        self.server_time = 0.0
        self.sent_ack = {}

    def control(self):
        """持续复制反馈沿用已安装的基线号，焦点同时携带目标生命周期。"""
        self.query += 1
        fields = [f"subscribe: true query_id: {self.query}"]
        if self.focus:
            fields.append(f"focus_entity_id: {self.focus['entity_id']} "
                          f"focus_generation: {self.focus['entity_generation']}")
        for entity, ack in self.client.receiver.feedback.items():
            if self.sent_ack.get(entity) == ack:
                continue
            visibility, snapshot, rebuild = ack
            fields.append(f"feedback {{entity_id: {entity} visibility_seq: {visibility} "
                          f"snapshot_id: {snapshot} rebuild: {str(rebuild).lower()}}}")
            self.sent_ack[entity] = ack
        self.client.send("ReplicaPoll", "REPLICA_POLL", " ".join(fields))

    def estimate_tick(self):
        """按到达时的最近采样和单调时钟估算服务器步，记录接收端状态年龄。"""
        elapsed = max(0.0, time.monotonic() - self.server_time)
        return self.server_tick + elapsed * 20

    def wait(self, description, condition):
        """安装到满足实际观察条件为止，单次收包有套接字截止时间。"""
        deadline = time.monotonic() + 5
        while not condition():
            require(time.monotonic() < deadline, f"等待{description}超时 {self.poses}")
            channel, kind, data = self.client.packet()
            arrived = time.monotonic()
            if kind == "REPLICA_WARNING":
                require(channel == b"S", "来袭预警未走可靠通道")
                warning = self.client.protocol.decode("ReplicaWarning", data)
                # 当前告警携带的采样步也属于时钟下界，超过历史估计时立即采用。
                received_tick = max(self.estimate_tick(), int(warning["server_tick"]))
                self.warnings.append((warning, received_tick, arrived))
                continue
            require(kind == "REPLICA_BLOCK", f"订阅收到意外消息 {kind}")
            block = self.client.protocol.decode("ReplicaBlock", data)
            require(block.get("status") == "STATE_AVAILABLE", f"订阅未就绪 {block}")
            if block.get("query_id"):
                self.acks.add(int(block["query_id"]))
                continue
            sample = int(block["server_tick"])
            if sample > self.server_tick:
                self.server_tick, self.server_time = sample, arrived
            self.client.receiver.apply(block)
            entity = int(block["entity_id"])
            self.poses[entity] = block
            if block.get("kind") != "BLOCK_DELTA":
                require(channel == b"S", "升档或生命周期更新未走可靠通道")
                self.control()


def check_stream(caster, observer, source, target):
    """从远景升到瞄准档、降回远景，再对同一远景来源检查预警和实际受伤。"""
    attacker = int(source["entity_id"])
    victim = int(target["entity_id"])
    # 当前院落中西侧角色与观察者在墙的同侧，通过权威位姿确认进入远景。
    require(observer.move(2, "x").get("status") == "APPLIED", "观察角色未向东移动")
    require(caster.move(2, "X").get("status") == "APPLIED", "攻击来源未向西移动")
    deadline = time.monotonic() + 3
    query = 750
    while True:
        query += 1
        observer.confirm(query)
        positions = observer.receiver.positions
        if attacker in positions and dist(positions[attacker], positions[victim]) > 4.25:
            break
        require(time.monotonic() < deadline, f"双方未进入远景 {positions}")
    require(observer.move(3, "0").get("status") == "APPLIED", "观察角色未停止移动")
    require(caster.move(3, "0").get("status") == "APPLIED", "攻击来源未停止移动")
    stream = StreamReceiver(observer)
    stream.control()
    subscription = stream.query
    stream.wait("订阅确认及主动远景更新", lambda: subscription in stream.acks and
                stream.poses.get(attacker, {}).get("coarse") == "true" and victim in stream.poses)
    stream.focus = source
    stream.control()
    stream.wait("瞄准目标的可靠精细基线", lambda:
                stream.poses[attacker].get("kind") == "BLOCK_BASELINE" and
                "coarse" not in stream.poses[attacker])
    stream.focus = None
    stream.control()
    stream.wait("攻击来源恢复远景", lambda: stream.poses[attacker].get("coarse") == "true")
    before = float(stream.poses[victim]["health"])
    issued = action(caster, 300, 10)
    require(issued.get("status") == "APPLIED", f"带前摇的测试技能未受理 {issued}")
    stream.wait("远景攻击的独立可靠预警", lambda: bool(stream.warnings))
    warning, received_tick, warning_time = stream.warnings[0]
    impact = int(warning["impact_tick"])
    require((warning.get("source_entity_id"), warning.get("source_generation"),
             warning.get("request_id")) == (str(attacker), source["entity_generation"], "300"),
            f"来袭公告来源错误 {warning}")
    require(int(warning["server_tick"]) < impact and received_tick < impact,
            f"预警晚于生效步 {warning} 客户端估计步={received_tick:.1f}")
    stream.wait("来袭来源可靠升档", lambda:
                "coarse" not in stream.poses[attacker] and
                stream.poses[attacker].get("kind") == "BLOCK_BASELINE")
    stream.wait("受击后的权威生命", lambda:
                float(stream.poses[victim].get("health", 0)) == before - 1)
    observed_lead_ms = (time.monotonic() - warning_time) * 1000
    age_ms = max(0, stream.estimate_tick() - int(stream.poses[victim]["pose_tick"])) * 50
    # 将同一来源固定为精细档再施放相同动作，两个档位受到相等的权威伤害。
    stream.focus = source
    stream.control()
    control_id = stream.query
    stream.wait("精细档控制已安装", lambda: control_id in stream.acks)
    repeated = action(caster, 301, 10)
    require(repeated.get("status") == "APPLIED", f"第二次独立施法未受理 {repeated}")
    stream.wait("精细档承受相同伤害", lambda:
                float(stream.poses[victim].get("health", 0)) == before - 2)
    print(f"主动复制来源={attacker} 受击={victim} 远景与精细档各损失1点生命 "
          f"预计生效前余量={(impact - received_tick) * 50:.0f}ms "
          f"收到预警至安装受击状态={observed_lead_ms:.0f}ms "
          f"已装本人状态年龄={age_ms:.0f}ms", flush=True)
