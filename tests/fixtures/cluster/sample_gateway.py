"""按已激活的样例 Space 归属刷新回环 Gateway；连接重建后通过原协议获取完整基线。"""

import argparse
from contextlib import ExitStack
import json
from pathlib import Path
import signal
import sys
import tempfile
import threading

sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "tools"))
from cluster.control import Cluster
from cluster_observe import transfer_trace_id
from worker_node import supervised


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gateway", required=True)
    parser.add_argument("--config", required=True, help="包含 isolated_fixture 的 JSON 配置模板")
    args = parser.parse_args()
    config = json.loads(Path(args.config).read_text())
    network = config["network"]
    fixture = network["isolated_fixture"]
    space = int(fixture["space_id"])
    stop = threading.Event()
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, lambda *_: stop.set())
    store = Cluster()
    current = None
    with tempfile.TemporaryDirectory() as directory, ExitStack() as process:
        path = Path(directory) / "gateway.json"
        while not stop.is_set():
            try:
                owner = store.owner(space)
                route_trace = ""
                if owner and owner["transfer_id"]:
                    tx = store.transfer(owner["transfer_id"])
                    if tx["new_epoch"] == owner["epoch"]:
                        if tx["state"] == "COMMITTED":
                            owner = None
                        elif tx["state"] in ("ACTIVATED", "CLEANED"):
                            transfer_id = tx["transfer_id"]
                            route_trace = (f" transfer_id={transfer_id}"
                                           f" trace_id={transfer_trace_id(transfer_id)}")
                if owner and (owner["instance"], owner["epoch"]) != current:
                    node = store.worker(owner["instance"])
                    if node:
                        host, port = node["scene"].rsplit(":", 1)
                        network["scene"] = dict(host=host.strip("[]"), port=int(port))
                        fixture.update(worker_instance_id=owner["instance"],
                                       space_owner_epoch=owner["epoch"])
                        process.close()
                        current = None
                        path.write_text(json.dumps(config))
                        child, _ = process.enter_context(supervised(args.gateway, path, "gateway"))
                        current = owner["instance"], owner["epoch"]
                        print(f"event=route_ready space={space} epoch={owner['epoch']}"
                              f" worker={owner['instance']}{route_trace}", flush=True)
                if current and child.poll() is not None:
                    process.close()
                    current = None
            except Exception as error:
                print(f"event=route_refresh_failed space={space} reason={error}", flush=True)
            stop.wait(0.5)


if __name__ == "__main__":
    main()
