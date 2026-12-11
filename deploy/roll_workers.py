"""根据 Helm 更新后的 StatefulSet 逐个预热和排空 Worker，用稳定交接号核对归属后替换 Pod。"""

import argparse
import json
import subprocess
import time
import uuid


def main():
    """保留一个新版本的临时副本，所有操作绑定显式 namespace 和 Helm release。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--namespace", required=True)
    parser.add_argument("--release", required=True)
    parser.add_argument("--replicas", type=int, required=True)
    args = parser.parse_args()
    if args.replicas < 1:
        parser.error("至少需要一个最终副本")
    base = args.release + "-game-worker"

    def kube(*command):
        return subprocess.check_output(["kubectl", "-n", args.namespace, *command],
                                       text=True, timeout=100).strip()

    def manage(*command):
        return json.loads(kube("exec", "deployment/" + args.release + "-control", "--",
                               "/usr/bin/python3", "/opt/pop/tools/space_manager.py",
                               "--socket", "/tmp/pop/control.sock", *command))

    def ready(ordinal, revision=None):
        deadline = time.monotonic() + 180
        pod = f"{base}-{ordinal}"
        while time.monotonic() < deadline:
            data = kube("get", "pod", pod, "--ignore-not-found", "-o", "json")
            if data:
                node = json.loads(data)
                label = node["metadata"]["labels"].get("controller-revision-hash")
                conditions = node.get("status", {}).get("conditions", [])
                if (not node["metadata"].get("deletionTimestamp")
                    and (not revision or revision == label)
                    and any(c["type"] == "Ready" and c["status"] == "True"
                            for c in conditions)):
                    instance = kube("exec", pod, "--", "/usr/bin/python3", "-c",
                                    "print(open('/tmp/worker.ready').read())")
                    return str(uuid.UUID(instance)), label
            time.sleep(1)
        raise RuntimeError("等待 Worker 实际注册就绪超时：" + pod)

    def evacuate(source, target):
        manage("drain", source)
        while manage("evacuate-players", source, target)["moved"]:
            pass
        for owner in manage("owners"):
            if owner["instance"] != source:
                continue
            space = str(owner["space"])
            transfer = "roll-" + uuid.uuid5(uuid.NAMESPACE_OID,
                                            f"{space}/{source}/{target}").hex
            result = manage("move", space, target, transfer)
            if result["state"] not in ("ACTIVATED", "CLEANED"):
                raise RuntimeError("交接仍在进行：" + transfer)
            print(f"space={space} transfer={transfer} source={source} target={target}")
        for owner in manage("owners"):
            if owner["instance"] == source or (owner["pending"] and owner["desired"] == source):
                raise RuntimeError("排空后仍有关联归属或在途交接：" + source)

    workload = json.loads(kube("get", "statefulset", base, "-o", "json"))
    if (workload["spec"]["updateStrategy"]["type"] != "OnDelete"
        or workload["spec"]["replicas"] not in (args.replicas, args.replicas + 1)
        or workload["status"].get("observedGeneration") != workload["metadata"]["generation"]):
        raise RuntimeError("副本数、更新策略或控制器观察代次与预期不符")
    revision = workload["status"]["updateRevision"]
    kube("scale", "statefulset", base, "--replicas=" + str(args.replicas + 1))
    surge, _ = ready(args.replicas, revision)
    for ordinal in range(args.replicas):
        source, current = ready(ordinal)
        if current != revision:
            evacuate(source, surge)
            kube("delete", "pod", f"{base}-{ordinal}", "--wait=true", "--timeout=90s")
            ready(ordinal, revision)
    # 临时副本先迁至新正式副本，缩容只回收已排空的最高序号。
    steady, _ = ready(0, revision)
    evacuate(surge, steady)
    kube("scale", "statefulset", base, "--replicas=" + str(args.replicas))
    kube("wait", "--for=delete", "pod/" + f"{base}-{args.replicas}", "--timeout=90s")


if __name__ == "__main__":
    main()
