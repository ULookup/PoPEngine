"""从实际交接、gRPC 调用和 Scene 日志导出 OTLP 追踪与 Prometheus 指标。"""

from collections import Counter
from contextlib import contextmanager
from contextvars import ContextVar
from functools import wraps
from hashlib import sha256
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from queue import Full, Queue
import re
import secrets
import threading
import time
from urllib.request import Request, urlopen


_parent = ContextVar("cluster_trace_parent", default=None)
_sampled = re.compile(r"00-([0-9a-f]{32})-([0-9a-f]{16})-01")
_field = re.compile(r"(\w+)=([^\s]+)")
_observer = None


def attributes(values):
    """OTLP 的 int64 编为十进制文本；指标标签只使用有限的队列与结果类别。"""
    return [{"key": key, "value": {"intValue" if isinstance(value, int)
                                   else "stringValue": str(value)}}
            for key, value in values.items()]


def otlp_span(trace, span, parent, name, kind, start_ns, duration_ns, ok, fields):
    result = dict(traceId=trace, spanId=span, name=name, kind=kind,
                  startTimeUnixNano=str(start_ns),
                  endTimeUnixNano=str(start_ns + duration_ns),
                  status={"code": 1 if ok else 2}, attributes=attributes(fields))
    if parent:
        result["parentSpanId"] = parent
    return result


class Observer:
    """每个代理拥有自己的队列采样与一个有界后台导出通道。"""

    def __init__(self, service, endpoint):
        self.service = service
        self.endpoint = endpoint
        self.lock = threading.Lock()
        self.queues = {}
        self.lag = {}
        self.checkpoints = Counter()
        self.lost_spans = 0
        self.outgoing = Queue(maxsize=256)
        if endpoint:
            threading.Thread(target=self.export, daemon=True).start()

    def queue_span(self, span):
        if self.endpoint:
            try:
                self.outgoing.put_nowait(span)
            except Full:
                with self.lock:
                    self.lost_spans += 1

    def export(self):
        """Collector 暂停时仅计量丢失的遥测，业务调用无需等待 HTTP。"""
        resource = {"attributes": attributes({"service.name": self.service})}
        while True:
            span = self.outgoing.get()
            record = {"resource": resource, "scopeSpans": [
                {"scope": {"name": "popengine.cluster"}, "spans": [span]}]}
            payload = json.dumps({"resourceSpans": [record]}).encode()
            try:
                request = Request(self.endpoint, data=payload,
                                  headers={"Content-Type": "application/json"})
                with urlopen(request, timeout=2) as response:
                    reply = json.loads(response.read(65536) or b"{}")
                    if not isinstance(reply, dict):
                        raise ValueError("invalid OTLP response")
                    partial = reply.get("partialSuccess", {})
                    lost = int(partial.get("rejectedSpans", 0)) if isinstance(partial, dict) else 1
            except (OSError, ValueError):
                lost = 1
            with self.lock:
                self.lost_spans += lost

    def metrics(self):
        with self.lock:
            lanes = {}
            for (_, lane), (entries, size, oldest) in self.queues.items():
                count, total, maximum = lanes.get(lane, (0, 0, 0))
                lanes[lane] = count + entries, total + size, max(maximum, oldest)
            lag = max(self.lag.values(), default=0)
            counts = self.checkpoints.copy()
            lost = self.lost_spans
        lines = ["# TYPE popengine_trace_spans_dropped_total counter",
                 f"popengine_trace_spans_dropped_total {lost}"]
        if self.service == "game_worker":
            lines.extend(["# TYPE popengine_checkpoint_lag_ticks gauge",
                          f"popengine_checkpoint_lag_ticks {lag}"])
            for index, key in enumerate(("entries", "bytes", "oldest_milliseconds")):
                metric = "popengine_queue_" + key
                lines.append(f"# TYPE {metric} gauge")
                for lane, values in sorted(lanes.items()):
                    lines.append(f'{metric}{{lane="{lane}"}} {values[index]}')
        elif self.service == "control":
            lines.append("# TYPE popengine_checkpoints_total counter")
            for status in ("saved", "failed"):
                lines.append(f'popengine_checkpoints_total{{result="{status}"}} {counts[status]}')
        return ("\n".join(lines) + "\n").encode()

    def read_worker(self, line):
        """丢弃未用于遥测的日志，冻结后移除该场最后一帧队列样本。"""
        if not any(marker in line for marker in (
                "event=tick ", "event=queue ", "event=space_control ",
                "event=worker_rpc_trace ")):
            return
        fields = dict(_field.findall(line))
        event = fields.get("event")
        try:
            space = int(fields["space"])
            if event == "worker_rpc_trace":
                match = _sampled.fullmatch(fields["traceparent"])
                if match:
                    self.queue_span(otlp_span(
                        match[1], secrets.token_hex(8), match[2],
                        "worker." + fields["action"].lower(), 2, int(fields["start_ns"]),
                        int(fields["elapsed_ns"]), fields["ok"] == "true",
                        {"transfer_id": fields["transfer_id"], "space": space,
                         "epoch": int(fields["epoch"]),
                         "worker.instance": fields["worker_instance_id"]}))
            else:
                with self.lock:
                    if event == "queue" and fields["lane"] in ("0", "1", "2", "3"):
                        self.queues[space, fields["lane"]] = tuple(
                            int(fields[key]) for key in ("entries", "bytes", "oldest_ms"))
                    elif event == "tick":
                        self.lag[space] = int(fields["checkpoint_lag_ticks"])
                    elif event == "space_control" and fields.get("active") == "false":
                        self.lag.pop(space, None)
                        for lane in ("0", "1", "2", "3"):
                            self.queues.pop((space, lane), None)
        except (KeyError, ValueError):
            return


def start_observability(service):
    """启用部署显式配置的端点；指标 HTTP 只提供低基数聚合。"""
    global _observer
    traces = os.environ.get("OTEL_EXPORTER_OTLP_TRACES_ENDPOINT", "")
    base = os.environ.get("OTEL_EXPORTER_OTLP_ENDPOINT", "")
    endpoint = traces or (base.rstrip("/") + "/v1/traces" if base else "")
    listen = os.environ.get("POP_METRICS_LISTEN", "")
    if not listen and not endpoint:
        return
    observer = Observer(service, endpoint)
    if listen:
        class Metrics(BaseHTTPRequestHandler):
            """仅处理 Prometheus 的文本抓取。"""

            def do_GET(self):
                if self.path != "/metrics":
                    self.send_error(404)
                    return
                data = observer.metrics()
                self.send_response(200)
                self.send_header("Content-Type", "text/plain; version=0.0.4; charset=utf-8")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def log_message(self, *args):
                pass

        host, port = listen.rsplit(":", 1)
        server = HTTPServer((host, int(port)), Metrics)
        threading.Thread(target=server.serve_forever, daemon=True).start()
    _observer = observer


def observe_worker_line(line):
    if _observer and _observer.service == "game_worker":
        _observer.read_worker(line)


def checkpoint_event(name, fields):
    """只累计已保存的检查点和明确报告的失败。"""
    if _observer and name in ("checkpoint_saved", "checkpoint_failed"):
        with _observer.lock:
            _observer.checkpoints[name.split("_", 1)[1]] += 1


@contextmanager
def span(name, kind, trace, transfer_id, parent, fields):
    """为单次尝试建立独立跨度，同一世界的相同业务 ID 在重试时仍可关联。"""
    span_id = secrets.token_hex(8)
    token = _parent.set((trace, span_id, transfer_id))
    start_ns = time.time_ns()
    started = time.monotonic_ns()
    ok = False
    try:
        yield
        ok = True
    finally:
        _parent.reset(token)
        elapsed = time.monotonic_ns() - started
        print(json.dumps(dict(event="transfer_stage", transfer_id=transfer_id,
                              trace_id=trace, span_id=span_id, stage=name,
                              duration_ns=elapsed, ok=ok, **fields)), flush=True)
        if _observer and _observer.endpoint:
            _observer.queue_span(otlp_span(
                trace, span_id, parent, name, kind, start_ns, elapsed,
                ok, {"transfer_id": transfer_id, **fields}))


def transfer_trace_id(transfer_id):
    """按世界和交接号关联协调器、Worker 与观察到新归属的网关。"""
    world = os.environ.get("POP_WORLD", "sample")
    return sha256(f"{world}\0{transfer_id}".encode()).hexdigest()[:32]


def trace_transfer(function):
    @wraps(function)
    def traced(self, space, target, transfer_id):
        trace = transfer_trace_id(transfer_id)
        with span("space.transfer", 1, trace, transfer_id, "",
                  {"space": space, "target.instance": target}):
            return function(self, space, target, transfer_id)
    return traced


def trace_rpc(function):
    @wraps(function)
    def traced(self, instance, action, space=0, epoch=0, **fields):
        current = _parent.get()
        if not current:
            return function(self, instance, action, space, epoch, **fields)
        trace, parent, transfer_id = current
        with span("rpc." + action.lower(), 3, trace, transfer_id, parent,
                  {"space": space, "epoch": epoch, "worker.instance": instance}):
            return function(self, instance, action, space, epoch, **fields)
    return traced


def trace_store(function):
    @wraps(function)
    def traced(*args, **kwargs):
        current = _parent.get()
        if not current:
            return function(*args, **kwargs)
        trace, parent, transfer_id = current
        with span("store." + function.__name__, 1, trace, transfer_id, parent, {}):
            return function(*args, **kwargs)
    return traced


def trace_environment():
    """将当前 client span 通过管理客户端传给目标 Worker 的 gRPC metadata。"""
    env = os.environ.copy()
    for key in ("POP_TRACEPARENT", "POP_TRACE_TRANSFER_ID"):
        env.pop(key, None)
    if current := _parent.get():
        trace, parent, transfer_id = current
        env["POP_TRACEPARENT"] = f"00-{trace}-{parent}-01"
        env["POP_TRACE_TRANSFER_ID"] = transfer_id
    return env
