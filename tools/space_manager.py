"""管理本世界分片的 Space 放置、检查点、规则发布与交接，通过本地套接字接受运维命令。"""

import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import signal
import socket
import stat
import subprocess
import sys
import threading

from cluster.control import Cluster
from cluster_observe import (checkpoint_event, start_observability, trace_environment,
                             trace_rpc, trace_transfer)
from worker_node import supervised


def event(name, **fields):
    """使用稳定字段记录业务完成点，恢复包和连接凭据不进入日志。"""
    checkpoint_event(name, fields)
    print(json.dumps({"event": name, **fields}, ensure_ascii=False), flush=True)


class Manager:
    """单世界控制候选；每笔权威决定由 MySQL 在同一事务重检任期和承载代次。"""

    def __init__(self, store, holder):
        self.store = store
        self.holder = holder
        self.lease_lock = threading.Lock()
        self.space_locks = [threading.Lock() for _ in range(64)]

    def space_lock(self, space):
        return self.space_locks[space % len(self.space_locks)]

    def term(self):
        with self.lease_lock:
            return self.store.acquire(self.holder)

    @trace_rpc
    def rpc(self, instance, action, space=0, epoch=0, **fields):
        registration = self.store.worker(instance)
        if not registration:
            raise RuntimeError("worker registration unavailable")
        request = dict(action=action, instance=instance, space=space, epoch=epoch,
                       **fields)
        result = subprocess.run(
            [os.environ.get("POP_CLUSTER_WORKER", "cluster_worker"),
             registration["endpoint"]], input=json.dumps(request), text=True,
            capture_output=True, timeout=6, env=trace_environment())
        if result.returncode:
            raise RuntimeError(result.stderr.strip()[-500:] or "worker RPC failed")
        reply = json.loads(result.stdout)
        if reply["instance"] != instance or reply["artifact"] != registration["artifact"]:
            raise RuntimeError("worker registration and RPC identity differ")
        return reply

    def available(self, instance, space):
        state = self.rpc(instance, "STATUS", space)
        if state.get("draining") or int(state.get("epoch", 0)):
            raise RuntimeError("destination unavailable for new placement")

    def place(self, space, instance):
        owner = self.store.owner(space)
        if not owner:
            self.available(instance, space)
        owner = self.store.place(self.holder, self.term(), space, instance)
        if owner["instance"] != instance or int(owner["epoch"]) != 1:
            raise RuntimeError("initial placement superseded")
        self.rpc(instance, "ACTIVATE", space, 1)
        return owner

    def checkpoint(self, space):
        owner = self.store.owner(space)
        if not owner:
            raise RuntimeError("unknown space")
        source, epoch = owner["instance"], int(owner["epoch"])
        image = self.rpc(source, "CHECKPOINT", space, epoch)
        release = self.store.active_release(space)
        if release and (int(image.get("decisionSeq", 0)) != release["decision_seq"] or
                        int(image.get("ruleset", 0)) != release["ruleset"] or
                        int(image.get("config", 0)) != release["config"]):
            self.term()
            self.apply_release(release, source, epoch)
            image = self.rpc(source, "CHECKPOINT", space, epoch)
        tick = int(image["tick"])
        digest = self.store.save(space, source, epoch, tick,
                                 base64.b64decode(image["checkpoint"], validate=True))
        self.rpc(source, "CONFIRM_CHECKPOINT", space, epoch, tick=tick)
        event("checkpoint_saved", space=space, epoch=epoch, tick=tick)
        return dict(space=space, epoch=epoch, tick=tick, digest=digest)

    def restore(self, transfer, digest):
        payload = base64.b64encode(self.store.load(digest)).decode("ascii")
        self.rpc(transfer["target"], "RESTORE", transfer["space"], transfer["new_epoch"],
                 checkpoint=payload, operation=transfer["transfer_id"])

    def apply_release(self, release, instance, epoch):
        return self.rpc(instance, "SWITCH_RULES", release["space"], epoch,
                        package=release["package"], ruleset=release["ruleset"],
                        config=release["config"], decisionSeq=release["decision_seq"],
                        operation=release["release_id"])

    def release(self, space, package, release_id):
        owner = self.store.owner(space)
        if not owner:
            raise RuntimeError("unknown space")
        source, epoch = owner["instance"], int(owner["epoch"])
        validated = self.rpc(source, "VALIDATE_RULES", space, epoch,
                             package=package, operation=release_id)
        self.store.release(self.holder, self.term(), space, source, epoch, release_id,
                           int(validated["ruleset"]), int(validated["config"]), package)
        latest = self.store.active_release(space)
        self.apply_release(latest, source, epoch)
        return latest

    def resume_cancelled(self, tx, *, force=False):
        """仅在源仍保有已取消交接的原代次时补做复开，失联源等待退出证据。"""
        owner = self.store.owner(tx["space"])
        if (owner["transfer_id"] != tx["transfer_id"] or owner["pending"] or
                owner["instance"] != tx["source"] or owner["epoch"] != tx["old_epoch"]):
            return
        if self.store.exit_proof(tx["source"]):
            return
        if force or not int(self.rpc(tx["source"], "STATUS", tx["space"]).get("epoch", 0)):
            self.rpc(tx["source"], "RESUME", tx["space"], tx["old_epoch"],
                     operation=tx["transfer_id"])

    def cancel(self, transfer_id):
        tx = self.store.transfer(transfer_id)
        if not tx:
            raise RuntimeError("unknown transfer")
        with self.space_lock(tx["space"]):
            tx = self.store.cancel(self.holder, self.term(), transfer_id)
            self.resume_cancelled(tx, force=True)
            return tx

    @trace_transfer
    def move(self, space, target, transfer_id):
        tx = self.store.transfer(transfer_id)
        if tx and (tx["space"] != space or tx["target"] != target):
            raise RuntimeError("transfer ID already used with different arguments")
        if not tx:
            owner = self.store.owner(space)
            if not owner:
                raise RuntimeError("unknown space")
            if owner["transfer_id"]:
                last = self.store.transfer(owner["transfer_id"])
                if last["state"] == "CANCELLED":
                    self.resume_cancelled(last, force=True)
            self.available(target, space)
            tx = self.store.begin(self.holder, self.term(), space, owner["instance"],
                                  owner["epoch"], target, transfer_id)
        if tx["state"] in ("ACTIVATED", "CLEANED"):
            return tx
        if tx["state"] == "CANCELLED":
            raise RuntimeError("transfer was cancelled")
        source, epoch = tx["source"], tx["old_epoch"]
        self.term()
        if tx["state"] == "PREPARING":
            tx = self.store.copying(self.holder, self.term(), transfer_id)
        if tx["state"] == "COPYING":
            proof = self.store.exit_proof(source)
            owner = self.store.owner(space)
            if owner["instance"] != source or owner["epoch"] != epoch:
                raise RuntimeError("source no longer owns the space")
            if proof:
                if proof.get("instance") != source or "returncode" not in proof:
                    raise RuntimeError("invalid node exit proof")
                if not owner["digest"]:
                    raise RuntimeError("no recoverable checkpoint for this owner")
                tick, digest = owner["tick"], owner["digest"]
                evidence = dict(kind="process-exit", detail=proof)
            else:
                # 先预装可恢复的原规则和成员。源在复制阶段继续提交 Tick。
                if not owner["digest"]:
                    owner = self.checkpoint(space)
                self.restore(tx, owner["digest"])
                release = self.store.active_release(space)
                if release:
                    self.apply_release(release, target, tx["new_epoch"])
                image = self.rpc(source, "FREEZE", space, epoch, operation=transfer_id)
                tick = int(image["tick"])
                digest = self.store.save(space, source, epoch, tick,
                                         base64.b64decode(image["checkpoint"], validate=True))
                evidence = dict(kind="frozen", detail=transfer_id)
            tx = self.store.frozen(self.holder, self.term(), transfer_id, source, epoch,
                                   tick, digest, dict(evidence, instance=source,
                                                      space=space, epoch=epoch))
        if tx["state"] == "FROZEN":
            self.restore(tx, tx["digest"])
            latest = self.store.active_release(space)
            if latest:
                self.apply_release(latest, target, tx["new_epoch"])
            tx = self.store.commit(self.holder, self.term(), transfer_id, source, epoch,
                                   tx["tick"], tx["digest"], tx["evidence"])
        owner = self.store.owner(space)
        if owner["instance"] != target or owner["epoch"] != tx["new_epoch"]:
            raise RuntimeError("committed transfer has a newer owner")
        status = self.rpc(target, "STATUS", space)
        if int(status.get("epoch", 0)) != tx["new_epoch"]:
            self.restore(tx, tx["digest"])
            latest = self.store.active_release(space)
            if latest:
                self.apply_release(latest, target, tx["new_epoch"])
            self.rpc(target, "ACTIVATE", space, tx["new_epoch"], operation=transfer_id)
        tx = self.store.activate(self.holder, self.term(), transfer_id)
        event("transfer_activated", transfer_id=transfer_id, space=space,
              epoch=tx["new_epoch"], target=target, recovery_tick=tx["tick"])
        return tx

    def advance_avatar(self, tx):
        """按世界分片的原交接号继续，提交后只可完成目标激活。"""
        xid, src, dst = tx["transfer_id"], tx["source"], tx["target"]

        def step(action, **args):
            return self.store.avatar_step(action, self.holder, self.term(), xid, **args)

        if tx["state"] == "REQUESTED":
            tx = step("prepare")
        if tx["state"] not in ("PREPARING", "COPYING", "COMMITTED"):
            return tx
        source, target = self.store.owner(src), self.store.owner(dst)
        def rpc(owner, action):
            return self.rpc(owner["instance"], action, owner["space"], owner["epoch"], operation=xid)
        if tx["state"] == "PREPARING":
            if self.store.exit_proof(source["instance"]) or self.store.exit_proof(target["instance"]):
                return step("cancel")
            try:
                rpc(target, "INSPECT_ARRIVAL")
            except RuntimeError as error:
                if str(error) in ("target refuses avatar spawn", "target draining"):
                    return step("cancel")
                raise
            tx = step("ready")
        if tx["state"] == "COPYING":
            if self.store.exit_proof(source["instance"]):
                return step("cancel")
            final = rpc(source, "DEPART_AVATAR")
            image = base64.b64decode(final["checkpoint"], validate=True)
            digest = self.store.save_package(image)
            tx = step("commit", source_instance=source["instance"], target_instance=target["instance"],
                      digest=digest, carry={"image": image.hex()})
        if tx["state"] == "COMMITTED":
            if self.store.load(tx["digest"]).hex() != tx["carry"]["image"]:
                raise RuntimeError("map transfer package mismatch")
            if not self.store.exit_proof(source["instance"]):
                rpc(source, "FINISH_DEPARTURE")
            rpc(target, "ARRIVE_AVATAR")
            tx = step("activate")
            event("avatar_transfer_activated", transfer_id=xid, character=tx["character"],
                  source=src, target=dst, avatar_epoch=tx["old_epoch"]+1)
        return tx

    def maintain(self, space):
        """按原交接或发布决定续做，并持久保存该 Space 本轮完整边界。"""
        with self.space_lock(space):
            try:
                owner = self.store.owner(space)
                if owner["avatar_pending"]:
                    tx = self.store.pending_avatar(space)
                    if tx:
                        try:
                            self.advance_avatar(tx)
                        except Exception as error:
                            event("avatar_transfer_wait", transfer_id=tx["transfer_id"], space=space, reason=str(error))
                if owner["transfer_id"]:
                    tx = self.store.transfer(owner["transfer_id"])
                    if tx["state"] == "CANCELLED":
                        self.resume_cancelled(tx)
                    elif tx["state"] not in ("ACTIVATED", "CLEANED"):
                        self.move(space, tx["target"], tx["transfer_id"])
                elif owner["epoch"] == 1:
                    state = self.rpc(owner["instance"], "STATUS", space)
                    if not state.get("epoch"):
                        self.place(space, owner["instance"])
                self.checkpoint(space)
            except Exception as error:
                event("checkpoint_failed", space=space, reason=str(error))

    def dispatch(self, request):
        if request["command"] in ("place", "move", "release", "checkpoint"):
            with self.space_lock(int(request["space"])):
                return self.execute(request)
        return self.execute(request)

    def execute(self, request):
        action = request["command"]
        if action in ("place", "move", "owner", "release", "checkpoint"):
            space = int(request["space"])
        if action == "place":
            return self.place(space, request["instance"])
        if action == "move":
            return self.move(space, request["instance"], request["transfer_id"])
        if action == "release":
            return self.release(space, request["package"], request["release_id"])
        if action == "checkpoint":
            return self.checkpoint(space)
        if action == "evacuate-players":
            source, target = request["source"], request["instance"]
            old = self.store.worker(source)
            if not old:
                raise RuntimeError("source registration unavailable")
            if not old.get("player"):
                return {"moved": 0}
            new = self.store.worker(target)
            shard = old["player_shard"]
            shards = int(os.environ.get("POP_ASSET_PLAYER_SHARDS", "1"))
            if not new or not new.get("player") or new["player_shard"] != shard or not 0 <= shard < shards:
                raise RuntimeError("target Player unavailable for this shard")
            batch = self.store.draining_players(self.holder, self.term(), source, target, shard, shards)
            for character, epoch in batch:
                self.execute(dict(command="move-player", character=character, source=source, epoch=epoch,
                                  instance=target, transfer_id=f"roll-player-{character}-{epoch}"))
            return {"moved": len(batch)}
        if action in ("move-player", "player-transfer"):
            character = int(request["character"])
            xid = request["transfer_id"]
            if action == "player-transfer":
                return self.store.player_transfer(character, xid)
            prior = self.store.player_transfer(character, xid)
            if not prior:
                target = self.store.worker(request["instance"])
                shards = int(os.environ.get("POP_ASSET_PLAYER_SHARDS", "1"))
                if not target or not target.get("player") or target.get("player_shard") != character % shards:
                    raise RuntimeError("target Player unavailable for this shard")
            result = self.store.move_player(self.holder, self.term(), character,
                                            request["source"], int(request["epoch"]),
                                            request["instance"], xid)
            event("player_transfer_committed", transfer_id=xid, character=character,
                  target=result["target"], player_epoch=result["new_epoch"])
            return result
        if action == "owners":
            return self.store.owners()
        if action == "owner":
            return self.store.owner(space)
        if action == "clean":
            return self.store.clean(self.holder, self.term(), request["transfer_id"])
        if action == "cancel":
            return self.cancel(request["transfer_id"])
        if action == "transfer":
            return self.store.transfer(request["transfer_id"])
        if action == "drain":
            self.term()
            instance = request["instance"]
            # 先完成已经受理的迁入，否则排空可能截断 COMMITTED 到激活的过程。
            for owner in self.store.owners():
                if owner["desired"] != instance or not owner["transfer_id"]:
                    continue
                tx = self.store.transfer(owner["transfer_id"])
                if tx["state"] not in ("ACTIVATED", "CLEANED", "CANCELLED"):
                    with self.space_lock(owner["space"]):
                        self.move(owner["space"], instance, tx["transfer_id"])
            return self.rpc(instance, "DRAIN")
        raise ValueError("unknown operation")


def read_json(connection, *, limit=16384):
    """读取一条有上限的本地命令或答复，客户端与服务端均有截止时间。"""
    with connection.makefile("rb") as stream:
        data = stream.readline(limit + 1)
    if not data.endswith(b"\n") or len(data) > limit:
        raise ValueError("invalid local control message")
    return json.loads(data)


def write_json(connection, value):
    connection.sendall(json.dumps(value).encode("utf8") + b"\n")


def schedule(manager, stopped):
    """每五秒发现归属，在场景执行域之外并行保存各场；同一场只有一项在途。"""
    pending = {}
    with ThreadPoolExecutor(max_workers=4) as workers:
        while not stopped.wait(5):
            try:
                manager.term()
                for owner in manager.store.owners():
                    space = owner["space"]
                    if space not in pending or pending[space].done():
                        pending[space] = workers.submit(manager.maintain, space)
                pending = {space: task for space, task in pending.items()
                           if not task.done()}
            except Exception as error:
                event("control_unavailable", reason=str(error))


@contextmanager
def local_listener(path):
    """独占服务目录中的监听名，进程重启后回收上次崩溃留下的套接字。"""
    with path.with_suffix(".lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        if path.exists():
            if not path.is_socket():
                raise RuntimeError("control socket path occupied")
            path.unlink()
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
            server.bind(str(path))
            try:
                server.listen(8)
                server.settimeout(0.3)
                yield server
            finally:
                path.unlink(missing_ok=True)


def serve(args):
    path = Path(args.socket)
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    parent = path.parent.stat()
    if parent.st_uid != os.geteuid() or stat.S_IMODE(parent.st_mode) & 0o077:
        raise RuntimeError("control socket requires a private service directory")
    stopped = threading.Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: stopped.set())
    start_observability("control")
    with supervised(args.control, args.config, "control") as (child, holder):
        manager = Manager(Cluster(), holder)
        with local_listener(path) as server:
            worker = threading.Thread(target=schedule, args=(manager, stopped))
            worker.start()
            try:
                event("coordinator_ready", instance=holder)
                while not stopped.is_set() and child.poll() is None:
                    try:
                        client, _ = server.accept()
                    except TimeoutError:
                        continue
                    with client:
                        client.settimeout(3)
                        try:
                            reply = {"result": manager.dispatch(read_json(client))}
                        except Exception as error:
                            reply = {"error": str(error)}
                        try:
                            write_json(client, reply)
                        except OSError:
                            pass  # 调用方按原稳定标识查询已提交结果。
            finally:
                stopped.set()
                worker.join()
        if child.poll() not in (None, 0):
            raise RuntimeError("control process exited")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", default="/run/pop/control.sock")
    actions = parser.add_subparsers(dest="command", required=True)
    daemon = actions.add_parser("serve")
    for field in ("control", "config"):
        daemon.add_argument("--" + field, required=True)
    daemon.add_argument("--socket", default=argparse.SUPPRESS)
    for name, fields in {"owners": (), "place": ("space", "instance"),
                         "move": ("space", "instance", "transfer_id"),
                         "release": ("space", "package", "release_id"),
                         "move-player": ("character", "source", "epoch", "instance", "transfer_id"),
                         "player-transfer": ("character", "transfer_id"),
                         "evacuate-players": ("source", "instance"),
                         "drain": ("instance",), "transfer": ("transfer_id",),
                         "cancel": ("transfer_id",), "clean": ("transfer_id",),
                         "checkpoint": ("space",), "owner": ("space",)}.items():
        sub = actions.add_parser(name)
        for field in fields:
            sub.add_argument(field)
    args = parser.parse_args()
    if args.command == "serve":
        serve(args)
        return
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(90)
        client.connect(args.socket)
        write_json(client, vars(args))
        reply = read_json(client, limit=4 * 1024 * 1024)
        if "error" in reply:
            raise RuntimeError(reply["error"])
        print(json.dumps(reply["result"], ensure_ascii=False))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(str(exc), file=sys.stderr)
        sys.exit(1)
