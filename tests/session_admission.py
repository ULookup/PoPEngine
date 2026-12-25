"""经 HTTPS、mTLS RPC、QUIC 和 TCP/TLS 验证双账号入场、战斗和跨网关重连。"""

import ast
from contextlib import ExitStack, contextmanager
import http.client
import json
import os
from pathlib import Path
import signal
import ssl
import struct
import subprocess
import sys
import tempfile
from unittest.mock import patch
from urllib.parse import urlencode

from cluster_handoff import Service, endpoint
from asset_client import asset_dependencies, check_assets
from combat_client import action, check_actions, check_motion
from network_fixture import (connect, framed, issue_certificates, quoted, quic_session,
                             read_exact, running_process, running_role)
from process_lifecycle import worker_config
from realtime_integration import Protocol, SPACE, SceneClock, require, tls_files
from replication_integration import Receiver
from session_dependencies import session_dependencies
from session_ticket_check import check_restored_ticket
from stream_client import check_stream
from worker_node import runtime_environment

ROOT = Path(__file__).resolve().parents[1]
PASSWORD = "fixture\0suffix"
PASSWORD_HASH = ("$argon2id$v=19$m=64,t=2,p=1$dGVzdC1jcmVkZW50aWFscw$"
                 "owPc3USpZoaoAxLR6y8mGOCt9B7xW3BaFXuT4+hUhHU")


class Client:
    """单物理连接上的请求、基线确认与输入回执都从正式应用信封取得。"""

    def __init__(self, protocol, transport, quic=False):
        self.protocol = protocol
        self.transport = transport
        self.quic = quic
        self.receiver = Receiver()
        self.binding = None
        self.clock = SceneClock()
        self.action_times = {}
        self.receipt_id = 0
        self.pending_receipts = {}

    def receipt(self, kind):
        if kind not in {"PLAYER_INPUT", "PLAYER_ACTION", "MINING_COMMAND", "PUBLIC_COMMAND", "PURCHASE", "ITEM_USE"}:
            return 0
        self.receipt_id += 1
        self.pending_receipts[self.receipt_id] = kind
        return self.receipt_id

    def send(self, message, kind, fields, channel=b"S"):
        frame = self.protocol.envelope(message, kind, fields, self.receipt(kind))
        if self.quic:
            self.transport.send(channel, frame)
        else:
            self.transport.sendall(framed(frame))

    def packet(self):
        while True:
            channel, kind, data = self._packet()
            if kind != "COMMAND_RECEIVED":
                return channel, kind, data
            receipt = self.protocol.decode("CommandReceived", data)
            sent = self.pending_receipts.pop(int(receipt["receipt_id"]), None)
            require(sent == receipt["command_type"], "网关收件编号或类型不匹配")

    def _packet(self):
        """返回一条完整帧的通道、类型及原始载荷，持续推流允许异步交错。"""
        channel = b"S"
        if self.quic:
            channel, frame = self.transport.read()
        else:
            length, = struct.unpack("!I", read_exact(self.transport, 4))
            require(0 < length <= 65536, "invalid session frame size")
            frame = read_exact(self.transport, length)
        envelope = self.protocol.decode("Envelope", frame)
        data = ast.literal_eval("b" + envelope["payload"])
        require(len(data) == int(envelope["payload_length"]), "invalid envelope size")
        return channel, envelope["message_type"], data

    def read(self, kind, message, reliable=False):
        channel, received, data = self.packet()
        require(received == kind, f"expected {kind}, got {received}")
        require(not reliable or channel == b"S", f"{kind} 未走可靠通道")
        result = self.protocol.decode(message, data)
        if kind in {"INPUT_RECEIPT", "ACTION_RECEIPT"} and result.get("status") == "APPLIED":
            self.clock.observe(result["server_tick"])
        return result

    def result(self, rid):
        result = self.read("SESSION_RESULT", "SessionResult")
        require(result.get("request_id") == str(rid), "session request lost correlation")
        return result

    def bind(self, ticket):
        self.send("BindConnection", "BIND_CONNECTION",
                  f"request_id: 1 ticket: {quoted(bytes.fromhex(ticket))}")
        return self.result(1).get("status")

    def enter(self, character, rid, reconnect=False, space=SPACE):
        self.send("EnterWorld", "RECONNECT" if reconnect else "ENTER_WORLD",
                  f"request_id: {rid} character_id: {character} space_id: {space}")
        result = self.result(rid)
        if result.get("status") == "SESSION_READY":
            binding = (result["space_id"], result["entity_id"], result["entity_generation"],
                       result["session_epoch"])
            if self.binding != binding:
                self.binding = binding
                self.clock = SceneClock()
                self.action_times.clear()
                self.receiver = Receiver()
            self.clock.observe(result["server_tick"])
        return result

    def sample(self, query):
        first = self.read("REPLICA_BLOCK", "ReplicaBlock")
        require(first.get("status") == "STATE_AVAILABLE", f"unavailable observation {first}")
        blocks = [first] + [self.read("REPLICA_BLOCK", "ReplicaBlock")
                            for _ in range(1, int(first["block_count"]))]
        for block in blocks:
            require(block["query_id"] == str(query), "baseline request lost correlation")
            self.receiver.apply(block)
            if (self.binding and block["kind"] != "BLOCK_REMOVE" and
                    (block["space_id"], block["entity_id"], block["entity_generation"])
                    == self.binding[:3]):
                self.clock.observe(block["pose_tick"])
        return blocks

    def confirm(self, query):
        fields = [f"query_id: {query}"]
        for entity, (visibility, snapshot, _) in self.receiver.feedback.items():
            fields.append(f"feedback {{entity_id: {entity} visibility_seq: {visibility} "
                          f"snapshot_id: {snapshot}}}")
        self.send("ReplicaPoll", "REPLICA_POLL", " ".join(fields))
        return self.sample(query)

    def send_move(self, seq, state):
        """单独发送用于延迟处理权威校正的用例，目标时刻在发包前确定。"""
        self.send("PlayerInput", "PLAYER_INPUT",
                  f'input_seq: {seq} state: "{state}" {self.clock.fields()}', b"D")

    def move(self, seq, state):
        self.send_move(seq, state)
        result = self.read("INPUT_RECEIPT", "InputReceipt")
        require(result["input_seq"] == str(seq), "input lost correlation")
        return result


def exercise(root, build, compiler, nginx, sql, redis, broker_outage=None, domain=None):
    """在 Player 和权威 Scene 分属不同进程时沿目录解析真实归属。"""
    identities = ["worker", "gateway", "localhost", "coordinator", "platform"]
    if domain == "Season":
        identities.append("season-game")
    if domain == "Recovery":
        identities.append("map-game")
    issue_certificates(root, identities)
    os.environ.update(POP_CLUSTER_STORE=str(build / "cluster_store"),
                      POP_CLUSTER_WORKER=str(build / "cluster_worker"),
                      POP_CLUSTER_CA=str(root / "ca.crt"),
                      POP_CLUSTER_CERT=str(root / "coordinator.crt"),
                      POP_CLUSTER_KEY=str(root / "coordinator.key"),
                      POP_CLUSTER_SERVER_NAME="worker")
    sql(f"INSERT INTO phase6_auth.account VALUES (11,'{PASSWORD_HASH}'),(12,'{PASSWORD_HASH}');"
        "INSERT INTO phase6_auth.account_character(account_id,character_id) VALUES(11,501),(12,502),(11,503);")
    if domain == "Market":
        sql("INSERT INTO phase6_player.player_character(character_id,account_id) VALUES(502,12);"
            "INSERT INTO market_player_1.player_character(character_id,account_id) VALUES(501,11),(503,11);")
    else:
        sql("INSERT INTO phase6_player.player_character(character_id,account_id) VALUES(501,11),(502,12),(503,11);")

    def config(name, body):
        path = root / (name + ".yaml")
        path.write_text(json.dumps(body))
        return path

    def rpc(address, role, peer):
        return dict(**address, tls=tls_files(root, role, peer))

    auth, platform_http, control, player = (endpoint() for _ in range(4))
    scene, attach, admin, scene_player = (endpoint() for _ in range(4))
    # 市场场次的两台 Player 对应不同角色库。每个桶均有独立的业务与战斗端口。
    stores = [(endpoint(), endpoint()) for _ in range(2 if domain == "Market" else 1)]

    def store_channels(shard, role, peer):
        persistence, settlement = stores[shard]
        return dict(persistence=rpc(persistence, role, peer),
                    settlement=rpc(settlement, role, peer))

    def platform_config(name, http, sessions):
        return config(name, dict(role="platform", log_entries=128,
            network=dict(http=http, limits=dict(max_connections=1, queue_entries=8,
                queue_bytes=32768, timeout_ms=4000)), sessions=sessions))

    protocol = Protocol(compiler)
    with ExitStack() as stack:
        platform_sessions = dict(listen=rpc(auth, "platform", "gateway"),
                                 **store_channels(0, "platform", "worker"))
        if domain == "Season":
            season_admin = endpoint()
            platform_sessions["season_authority"] = rpc(season_admin, "platform", "season-game")
        primary = platform_config("platform", platform_http, platform_sessions)
        stack.enter_context(running_role(build / "platform", primary))
        if domain == "Market":
            # 仅首桶承载登录和全服市场协调。奇数桶独立处理其角色事务和投递。
            secondary = platform_config("platform-1", endpoint(), dict(
                storage_only=True, **store_channels(1, "platform", "worker")))
            with patch.dict(os.environ, POP_ASSET_PLAYER_SHARD="1",
                            POP_PLAYER_MYSQL_DATABASE="market_player_1"):
                stack.enter_context(running_role(build / "platform", secondary))
        https = endpoint()["port"]
        template = (ROOT / "tests/fixtures/network/platform.conf.in").read_text()
        template = template.replace("    server {", f"    limit_req_zone $binary_remote_addr zone=pop_auth:1m rate=10r/s;\n    upstream pop_platform {{server 127.0.0.1:{platform_http['port']};}}\n    server {{")
        template = template.replace("        location / {", f'        include "{ROOT}/deploy/nginx/auth.conf";\n        location / {{')
        for key, value in dict(HTTPS_PORT=https, PLATFORM_PORT=platform_http["port"],
                               CERTIFICATE=root/"localhost.crt", PRIVATE_KEY=root/"localhost.key").items():
            template = template.replace("@" + key + "@", str(value))
        nginx_file = root / "session-nginx.conf"
        nginx_file.write_text(template)
        stack.enter_context(running_process([nginx, "-p", str(root) + "/", "-c", nginx_file],
                                            "start worker process ", signal.SIGQUIT))

        def issue(account, password=PASSWORD, expected=200):
            context = ssl.create_default_context(cafile=str(root / "ca.crt"))
            conn = http.client.HTTPSConnection("127.0.0.1", https, context=context, timeout=6)
            try:
                conn.request("POST", "/auth/ticket", urlencode(dict(account_id=account, password=password)),
                             {"Content-Type": "application/x-www-form-urlencoded"})
                res = conn.getresponse()
                require(res.status == expected, f"expected HTTP {expected}, got {res.status}")
                return json.load(res)["ticket"] if expected == 200 else None
            finally:
                conn.close()

        def worker_sessions(address, attach_address, shard=0):
            return dict(listen=rpc(address, "worker", "gateway"),
                        **store_channels(shard, "worker", "platform"),
                        attach_listen=rpc(attach_address, "worker", "worker"),
                        control=rpc(control, "worker", "coordinator"),
                        attach_tls=tls_files(root, "worker", "worker"))

        fixtures = build / "tests/fixtures/scene"
        map_config = dict(map_file=str(fixtures/"courtyard.map.yaml"),
                          rule_config_file=str(fixtures/"combat.pb"),
                          rules_file=str(fixtures/"combat.lua"), view_radius_meters=8, near_radius_meters=0.5,
                          entities=[dict(entity_id=503, entity_generation=1, session_epoch=1,
                                         x=14, y=0, z=10)])
        if broker_outage:
            map_config["economy"] = {"item_health": {51: 7}}
            map_config["entities"][0].update(x=4, z=8, reward={"item": 53, "quantity": 3})
        def scene_node(name, scene, attach, admin, scene_player):
            """启动一台独立的、具有节点退出证明和动态入场能力的 Worker。"""
            spaces = [dict(space_id=SPACE, scene_shard=0, scene=map_config)]
            if domain == "Recovery":
                spaces.append(dict(space_id=SPACE + 1, scene_shard=0, scene=map_config))
            world = worker_config(spaces)
            world.update(network=dict(scene=scene, tls=tls_files(root, "worker", "gateway")),
                         cluster=dict(rpc=admin, tls=tls_files(root, "worker", "coordinator"), artifact="phase6"),
                         sessions=worker_sessions(scene_player, attach))
            if domain == "Recovery":
                world["cluster"]["releases"] = {"combat-next": {
                    "rule_config_file": str(fixtures/"combat_reversed.pb"),
                    "rules_file": str(fixtures/"combat.lua")}}
            process = Service(stack, sys.executable, "-B", ROOT/"tools/worker_node.py",
                              "--worker", build/"game_worker", "--config", config(name, world),
                              "--artifact", "phase6", "--endpoint", f"127.0.0.1:{admin['port']}",
                              "--scene-endpoint", f"127.0.0.1:{scene['port']}",
                              "--attach-endpoint", f"127.0.0.1:{attach['port']}",
                              "--player-endpoint", f"127.0.0.1:{scene_player['port']}")
            return process, process.line("event=worker_registered").split("instance=")[1]

        worker, instance = scene_node("scene", scene, attach, admin, scene_player)
        if domain == "Recovery":
            successor, next_instance = scene_node("successor", *(endpoint() for _ in range(4)))
        shard = worker_config([])
        shard.update(network=dict(scene=endpoint(), tls=tls_files(root, "worker", "gateway")),
                     sessions=worker_sessions(player, endpoint(), 1 if domain == "Market" else 0))
        if domain == "Recovery":
            home_admin = endpoint()
            shard["cluster"] = dict(rpc=home_admin, tls=tls_files(root, "worker", "coordinator"), artifact="phase6")
        player_config = config("player", shard)
        if domain == "Market":
            # 首个 Worker 同时承载场景和偶数角色。奇数角色由独立 Player 协调。
            players = [scene_player, player]
            with patch.dict(os.environ, dict(runtime_environment(), POP_ASSET_PLAYER_SHARD="1"),
                            clear=True):
                stack.enter_context(running_role(build / "game_worker", player_config))
        else:
            players = [player]
            home = stack.enter_context(ExitStack())
            if domain == "Recovery":
                node = Service(home, sys.executable, "-B", ROOT/"tools/worker_node.py",
                               "--worker", build/"game_worker", "--config", player_config, "--artifact", "phase6",
                               "--endpoint", f"127.0.0.1:{home_admin['port']}", "--player-endpoint", f"127.0.0.1:{player['port']}")
                node.line("event=worker_registered")
            else:
                # 独立 Player 未经过节点代理，复用相同的运行时环境过滤。
                with patch.dict(os.environ, runtime_environment(), clear=True):
                    home.enter_context(running_role(build / "game_worker", player_config))
        ctl = [sys.executable, "-B", ROOT/"tools/space_manager.py", "--socket", root/"control.sock"]
        control_sessions = dict(listen=rpc(control, "coordinator", "worker"))
        if domain == "Recovery":
            authority = endpoint()
            control_sessions["map_authority"] = rpc(authority, "coordinator", "map-game")
        ctl_config = config("control", dict(role="control", log_entries=128,
            network=dict(rpc=endpoint(), tls=tls_files(root, "coordinator", "worker")),
            sessions=control_sessions))
        manager = Service(stack, *ctl, "serve", "--control", build/"control", "--config", ctl_config)
        manager.line("coordinator_ready")
        subprocess.run([*ctl, "place", str(SPACE), instance], check=True, timeout=15, capture_output=True)
        sql(f"INSERT INTO admission_space(space_id,seat_limit,spawn_x,spawn_y,spawn_z,require_grant) "
            f"VALUES({SPACE},2,2,0,6,TRUE)")
        sql(f"INSERT INTO admission_grant(space_id,character_id) VALUES({SPACE},501),({SPACE},502)")
        ports = []
        for index in range(2):
            ingress = endpoint()
            settings = dict(ingress=ingress,
                            public_tls=tls_files(root, "localhost", "gateway"),
                            tls=tls_files(root, "gateway", "worker"))
            gateway = config("gateway-" + str(index), dict(role="gateway", log_entries=128,
                network=settings, sessions=dict(auth=rpc(auth, "gateway", "platform"),
                                                players=[rpc(address, "gateway", "worker") for address in players])))
            stack.enter_context(running_role(build/"gateway", gateway))
            ports.append(ingress["port"])

        @contextmanager
        def tcp_client(port):
            with connect(root, port, "localhost") as sock:
                yield Client(protocol, sock)

        def bind_once(ticket):
            with tcp_client(ports[0]) as client:
                status = client.bind(ticket)
                require(status in ("SESSION_READY", "SESSION_REJECTED"), f"uncertain bind {status}")
                return status == "SESSION_READY"

        if domain == "Recovery":
            from session_recovery import check_recovery
            subprocess.run([*ctl, "place", str(SPACE + 1), next_instance], check=True,
                           timeout=15, capture_output=True)
            sql(f"INSERT INTO admission_space VALUES({SPACE + 1},2,2,0,6,TRUE)")
            check_recovery(tcp_client, ports, issue, sql, ctl, worker, next_instance,
                           root, build, authority["port"], manager, home.close)
            return
        if domain == "Community":
            from community_client import check_community
            from public_client import check_selection

            check_selection(tcp_client, ports, issue)

            @contextmanager
            def quic_client(port):
                with quic_session(build / "quic_driver", port, root / "ca.crt") as stream:
                    yield Client(protocol, stream, quic=True)

            check_community(tcp_client, ports, issue, sql, quic_client)
            return
        if domain == "Season":
            from season_client import check_season
            check_season(tcp_client, ports, issue, sql, redis, root, build, season_admin["port"])
            return
        if domain == "Market":
            from market_client import check_market
            check_market(tcp_client, ports, issue, sql)
            return
        if broker_outage:
            check_assets(root, ports, tcp_client, issue, sql, broker_outage)
            return

        issue(11, password="wrong", expected=401)
        check_restored_ticket(issue(11), "phase6", redis, bind_once)
        require(sql("SELECT COUNT(*) FROM phase6_auth.auth_ticket_consumption") == "1",
                "replayed ticket was recorded more than once")
        quic = stack.enter_context(quic_session(build/"quic_driver", ports[0], root/"ca.crt"))
        first = Client(protocol, quic, quic=True)
        second = stack.enter_context(tcp_client(ports[0]))
        require(first.bind(issue(11)) == second.bind(issue(12)) == "SESSION_READY",
                "verified accounts could not bind")
        require(first.enter(502, 20).get("status") == "SESSION_REJECTED",
                "account entered another character")
        require(first.enter(503, 17).get("status") == "SESSION_REJECTED",
                "character without a game-issued Space grant was admitted")
        require(sql("SELECT reason FROM phase6_player.player_entry_request "
                    "WHERE character_id=503 AND request_id=17") == "space_grant_required",
                "entry did not check the game's Space grant")
        sql(f"INSERT INTO admission_grant(space_id,character_id) VALUES({SPACE},503)")
        require(first.enter(503, 18).get("status") == "SESSION_REJECTED",
                "player acquired a configured world entity")
        require(sql("SELECT reason FROM phase6_player.player_entry_request "
                    "WHERE character_id=503 AND request_id=18") == "scene_binding_refused",
                "authorized entry did not reach the authoritative Scene")
        require(sql("SELECT COUNT(*) FROM admission_seat WHERE character_id=503 "
                    "AND (state='RESERVED' OR has_avatar)") == "0",
                "rejected avatar left a prepare reservation occupying capacity")
        a = first.enter(501, 21)
        require(a.get("status") == "SESSION_READY", f"QUIC entry failed {a}")
        initial = first.sample(21)
        require(initial[0]["kind"] == "BLOCK_BASELINE", "first client missed full baseline")
        require(first.move(1, "x").get("status") == "REJECTED", "input before baseline accepted")
        require(action(first, 100, 2).get("status") == "REJECTED",
                "未确认本人基线即可发起战斗动作")
        first.confirm(22)
        sql(f"UPDATE admission_space SET spawn_x=4 WHERE space_id={SPACE}")
        b = second.enter(502, 31)
        require(b.get("status") == "SESSION_READY", f"TLS entry failed {b}")
        second.sample(31)
        second.confirm(32)
        first.confirm(23)
        require(first.receiver.positions.keys() == second.receiver.positions.keys() ==
                {int(a["entity_id"]), int(b["entity_id"])} and a["entity_id"] != b["entity_id"],
                "clients did not install two distinct avatars")
        repeated = second.enter(502, 31)
        require(repeated == b, f"repeated request changed the admission result: {repeated}")
        hit = check_actions(first, second, a, b)
        check_motion(first, second, int(a["entity_id"]))
        result = second.move(1, "x")
        require(result.get("status") == "APPLIED" and int(result.get("server_tick", 0)) > 0,
                f"authoritative input receipt missing {result}")
        new = stack.enter_context(tcp_client(ports[1]))
        require(new.bind(issue(11)) == "SESSION_READY", "reconnect auth failed")
        restored = new.enter(501, 41, reconnect=True)
        require(restored.get("status") == "SESSION_READY" and
                restored["entity_id"] == a["entity_id"] and
                int(restored["session_epoch"]) > int(a["session_epoch"]), f"invalid reconnect {restored}")
        blocks = new.sample(41)
        require({block["entity_id"] for block in blocks} == {a["entity_id"], b["entity_id"]} and
                all(block["kind"] == "BLOCK_BASELINE" for block in blocks),
                f"reconnect did not rebuild both baselines {blocks}")
        old = first.move(4, "x")
        require(old.get("status") == "STALE", f"obsolete gateway retained control {old}")
        require(action(first, 102, 1, b).get("status") == "STALE",
                "旧会话仍能发布新的战斗动作")
        new.confirm(42)
        require(action(new, 101, 1, b, original=first) == hit, "重连未按原号恢复战斗结果")
        require(new.move(1, "0").get("status") == "APPLIED", "new binding could not control avatar")
        require(sql("SELECT COUNT(*) FROM admission_seat WHERE state='ACTIVE'") == "2",
                "reconnect or duplicate request allocated another seat")
        print(f"正式双端入场 space={SPACE} entities={a['entity_id']},{b['entity_id']} "
              f"combat_request={hit['request_id']} combat_tick={hit['server_tick']} "
              f"reconnect={a['session_epoch']}->{restored['session_epoch']} "
              f"old_input={old['status']} seats=2", flush=True)
        check_stream(new, second, a, b)


if __name__ == "__main__":
    build, compiler, nginx = map(Path, sys.argv[1:4])
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        with session_dependencies(build, root) as (sql, redis):
            domain = sys.argv[4] if len(sys.argv) > 4 else None
            os.environ["POP_TEST_BUSINESS_CODEC"] = str(build / "business_codec")
            if domain == "Community":
                os.environ["POP_COMMUNITY_MATCH"] = "1"
                sql("SOURCE storage/community.sql\n")
                exercise(root, build, compiler, nginx, sql, redis, domain=domain)
            elif domain in ("Season", "Market"):
                with asset_dependencies(sql):
                    if domain == "Season":
                        os.environ["POP_SEASON_AMQP_URI"] = os.environ["POP_ASSET_AMQP_URI"]
                    else:
                        os.environ.update(POP_MARKET_ENABLED="1", POP_ASSET_PLAYER_SHARDS="2",
                                          POP_ASSET_PLAYER_SHARD="0")
                        sql("CREATE DATABASE market_player_1; GRANT ALL ON market_player_1.* TO 'pop'@'%';"
                            "USE market_player_1;\nSOURCE storage/player.sql\nSOURCE storage/assets.sql\n"
                            "SOURCE storage/market_player.sql\n")
                    schema = domain.lower()
                    sql(f"SOURCE storage/{schema}.sql\nUSE phase6_player;\n"
                        f"SOURCE storage/{schema}_player.sql\n")
                    exercise(root, build, compiler, nginx, sql, redis, domain=domain)
            elif domain in ("--assets", "Recovery"):
                with asset_dependencies(sql) as outage:
                    exercise(root, build, compiler, nginx, sql, redis, outage, domain)
            else:
                exercise(root, build, compiler, nginx, sql, redis)
