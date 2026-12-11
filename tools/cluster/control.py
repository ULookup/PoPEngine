"""为 Worker 节点代理和世界协调器提供实际目录、所有权事务及恢复包操作。"""

import hashlib
import json
import os
import re
import subprocess

from cluster_observe import trace_store


def _identifier(value):
    """目录路径使用单段实例身份，避免不同节点或世界的键混淆。"""
    if not isinstance(value, str) or not re.fullmatch(r"[A-Za-z0-9_.-]{1,96}", value):
        raise ValueError("invalid cluster identifier")
    return value


def _json(value):
    """为条件目录写和本地适配调用生成确定的 UTF-8 输入。"""
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


class Cluster:
    """按一个世界分片的配置访问真实后端；状态均从主写库或线性化目录读取。"""

    def __init__(self):
        self.binary = os.environ.get("POP_CLUSTER_STORE", "cluster_store")
        world = _identifier(os.environ.get("POP_WORLD", "sample"))
        self.prefix = f"/popengine/{world}/"

    def _run(self, *args, data=b""):
        proc = subprocess.run([self.binary, *map(str, args)], input=data,
                              capture_output=True, timeout=22)
        if proc.returncode:
            raise RuntimeError(proc.stderr.decode(errors="replace").strip() or
                               "cluster backend returned an unknown result")
        return proc.stdout

    def _entry(self, key):
        raw = self._run("dir", "get", self.prefix + key)
        if not raw:
            return 0, 0, None
        header, body = raw.split(b"\n", 1)
        create, mod = map(int, header.split())
        return create, mod, json.loads(body)

    def _cas(self, key, old_revision, value, ttl=0):
        reply = self._run("dir", "cas", self.prefix + key, old_revision, ttl,
                          data=_json(value))
        return reply == b"ok"

    def _db(self, action, **params):
        for key in ("space", "epoch", "tick", "candidate", "term", "ruleset", "config"):
            if key in params:
                allow_zero = (key == "tick" or (action, key) in
                              (("owners", "space"), ("acquire", "term")))
                value = params[key]
                if type(value) is not int or not int(not allow_zero) <= value < 2**64:
                    raise ValueError(f"invalid unsigned {key}")
        return json.loads(self._run("db", action, data=_json(params)))

    def _control(self, action, holder, term, **params):
        revision, _, leader = self._entry("coordinator")
        if leader != holder:
            raise RuntimeError("etcd candidate fenced")
        return self._db(action, holder=holder, term=term, candidate=revision,
                        **params)

    def player_transfer(self, character, transfer_id):
        """从角色分片读取原持有者、目标实例和已提交代次。"""
        return self._db("player_query", character=character, transfer_id=_identifier(transfer_id))

    def draining_players(self, holder, term, source, target, shard, shards):
        """封闭首次迁入，并返回本分片仍需逐一交接的一页已有角色。"""
        return self._control("player_drain", holder, term, character=shard or shards,
                             source=_identifier(source), target=_identifier(target))

    def move_player(self, holder, term, character, source, epoch, target, transfer_id):
        """用同一候选身份申请角色分片租约，再沿角色守卫行交接所有写入。"""
        return self._control("player_move", holder, term, character=character,
                             source=_identifier(source), target=_identifier(target),
                             epoch=epoch, transfer_id=_identifier(transfer_id))

    def register(self, instance, descriptor):
        """节点代理每次根据实际子进程状态续注册，停止后键自动过期。"""
        key = "workers/" + _identifier(instance)
        _, version, _ = self._entry(key)
        if not self._cas(key, version, descriptor, ttl=15):
            raise RuntimeError("worker registration raced")
        if descriptor.get("player"):
            # 分片入口退役时，Gateway 可借同库的其他实例解析当前角色持有者。
            key = f"player-shards/{descriptor['player_shard']}/{instance}"
            _, version, _ = self._entry(key)
            if not self._cas(key, version, descriptor["player"], ttl=15):
                raise RuntimeError("player shard registration raced")

    def worker(self, instance):
        """返回仍有租约的 Worker 端点、预热状态和制品。"""
        return self._entry("workers/" + _identifier(instance))[2]

    def record_exit(self, instance, descriptor):
        """可信节点代理回收直接子进程后登记；证明必须保留到故障接管。"""
        if descriptor.get("instance") != instance or not isinstance(
                descriptor.get("returncode"), int):
            raise ValueError("exit proof lacks waitpid result")
        key = "exits/" + _identifier(instance)
        if not self._cas(key, 0, descriptor) and self.exit_proof(instance) != descriptor:
            raise RuntimeError("conflicting process exit evidence")

    def exit_proof(self, instance):
        """取得节点独立保留的进程退出证明，注册失效本身无法生成证明。"""
        return self._entry("exits/" + _identifier(instance))[2]

    def acquire(self, holder):
        """先续 etcd 候选资格，再通过数据库时钟取得或续订控制任期。"""
        _identifier(holder)
        for _ in range(3):
            _, version, leader = self._entry("coordinator")
            if leader not in (None, holder):
                raise RuntimeError("another etcd candidate holds qualification")
            if self._cas("coordinator", version, holder, ttl=15):
                return self._control("acquire", holder, 0)
        raise RuntimeError("coordinator qualification raced")

    def owner(self, space):
        """从数据库主写入口返回当前实例、代次、活动交接与最近成功检查点。"""
        return self._db("owner", space=space)

    def owners(self):
        """按 SpaceId 分页读取；周期检查点后台不占有数据库长事务。"""
        result = []
        cursor = 0
        while True:
            page = self._db("owners", space=cursor) or []
            result.extend(page)
            if len(page) < 8:
                return result
            cursor = max(owner["space"] for owner in page)

    def desired(self, space):
        """读取 etcd 期望放置，路由使用者另行核对实际生效的数据库归属。"""
        entry = self._entry("desired/" + str(int(space)))[2]
        return entry["instance"] if entry else None

    def _publish_desired(self, space):
        """目录发布失败可按原请求重试；较早返回的写入不能覆盖较新意图。"""
        key = "desired/" + str(int(space))
        for _ in range(4):
            owner = self.owner(space)
            _, version, old = self._entry(key)
            value = dict(sequence=owner["placement_seq"], instance=owner["desired"])
            if old and old["sequence"] >= value["sequence"]:
                return
            if self._cas(key, version, value):
                return
        raise RuntimeError("desired placement raced; retry original operation")

    def place(self, holder, term, space, instance):
        """初始化新 Space 写权；重复请求返回原分配，已有其他归属则拒绝。"""
        result = self._control("place", holder, term, space=space,
                               instance=_identifier(instance))
        self._publish_desired(space)
        return result

    def transfer(self, transfer_id):
        """按原交接 ID 查询持久状态，不要求原控制任期仍有效。"""
        return self._db("transfer", transfer_id=_identifier(transfer_id))

    @trace_store
    def begin(self, holder, term, space, source, epoch, target, transfer_id):
        """登记搬迁并发布期望放置。源继续持有当前代次直到提交。"""
        result = self._control("begin", holder, term, space=space,
                               instance=_identifier(source), epoch=epoch,
                               target=_identifier(target),
                               transfer_id=_identifier(transfer_id))
        self._publish_desired(space)
        return result

    @trace_store
    def save(self, space, instance, epoch, tick, payload):
        """后台上传并回读核对恢复包，主库事务内校验写权与单调 Tick 后登记。"""
        digest = self.save_package(payload)
        return self._db("save", space=space, instance=_identifier(instance),
                        epoch=epoch, tick=tick, digest=digest)

    def save_package(self, payload):
        """将最终交接包保存且回读，先于世界分片登记持久引用。"""
        if not payload or len(payload) > 8 * 1024 * 1024:
            raise ValueError("invalid checkpoint size")
        digest = hashlib.sha256(payload).hexdigest()
        self._run("s3", "put", digest, data=payload)
        self.load(digest)
        return digest

    def avatar_step(self, action, holder, term, transfer_id, **params):
        """世界分片复核控制租约并串行提交单角色的阶段转换。"""
        return self._control("avatar_" + action, holder, term,
                             transfer_id=_identifier(transfer_id), **params)

    def pending_avatar(self, space):
        """仅部署启用游戏换图端点时装配；每一轮推进一个稳定业务号。"""
        return self._db("avatar_next", space=space)

    def load(self, digest):
        """恢复前核对持久引用的内容摘要，拒绝缺失及损坏的对象。"""
        if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise ValueError("invalid checkpoint digest")
        payload = self._run("s3", "get", digest)
        if hashlib.sha256(payload).hexdigest() != digest:
            raise RuntimeError("checkpoint digest mismatch")
        return payload

    @trace_store
    def copying(self, holder, term, transfer_id):
        """开始装载与追赶；此后需保留可能在途的源冻结决定。"""
        return self._control("copying", holder, term, transfer_id=_identifier(transfer_id))

    @trace_store
    def frozen(self, holder, term, transfer_id, source, epoch, tick, digest, evidence):
        """编排器取得冻结回包或可信节点退出证明后登记最后一个有效恢复包。"""
        if evidence.get("kind") == "process-exit":
            proof = self.exit_proof(source)
            if not proof or proof != evidence.get("detail"):
                raise RuntimeError("source exit is unconfirmed")
        self.load(digest)
        return self._control("frozen", holder, term, transfer_id=_identifier(transfer_id),
                             instance=_identifier(source), epoch=epoch, tick=tick,
                             digest=digest, evidence=evidence)

    @trace_store
    def commit(self, holder, term, transfer_id, source, epoch, tick, digest, evidence):
        """引用已保存且核对过的隔离证据，持久提交新归属和更高的代次。"""
        return self._control("commit", holder, term, transfer_id=_identifier(transfer_id),
                             instance=_identifier(source), epoch=epoch, tick=tick,
                             digest=digest, evidence=evidence)

    @trace_store
    def activate(self, holder, term, transfer_id):
        """目标实例确认激活后持久登记；代次变化使旧激活结果失效。"""
        return self._control("activate", holder, term, transfer_id=_identifier(transfer_id))

    def clean(self, holder, term, transfer_id):
        """源进程已回收且后继检查点已持久化时结束交接，原号继续可查。"""
        tx = self.transfer(transfer_id)
        if not tx or tx["state"] not in ("ACTIVATED", "CLEANED"):
            raise RuntimeError("transfer is not activated")
        if tx["state"] == "CLEANED":
            return tx
        proof = self.exit_proof(tx["source"])
        if not proof or proof.get("instance") != tx["source"] or not isinstance(proof.get("returncode"), int):
            raise RuntimeError("source exit is unconfirmed")
        return self._control("clean", holder, term, transfer_id=_identifier(transfer_id), evidence=proof)

    def cancel(self, holder, term, transfer_id):
        """提交前持久取消交接，源经查询守卫后才可恢复运行。"""
        result = self._control("cancel", holder, term, transfer_id=_identifier(transfer_id))
        self._publish_desired(result["space"])
        return result

    def release(self, holder, term, space, instance, epoch, release_id, ruleset, config,
                package):
        """预热成功后保存样例规则发布决定；重试同一记录不会回拨活动版本。"""
        if not isinstance(package, str) or not re.fullmatch(r"[A-Za-z0-9_.-]{1,128}", package):
            raise ValueError("invalid rule package name")
        return self._control("release", holder, term, space=space,
                             instance=_identifier(instance), epoch=epoch,
                             release_id=_identifier(release_id), ruleset=ruleset,
                             config=config, package=package)

    def active_release(self, space):
        """恢复器在检查点之后套用已持久发布的最新规则包。"""
        return self._db("active_release", space=space)
