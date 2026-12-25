"""沿 Gateway 的独立普通状态通道读取整步统计，并检查查询与观察连接的关联。"""

import ast
import struct
import time

from network_fixture import connect, framed, quoted, read_exact, run_quic


def state_request(protocol, token, query_id):
    """由隔离客户端的凭据和关联号生成场景状态查询。"""
    fields = f"fixture_token: {quoted(token)} query_id: {query_id}"
    return protocol.envelope("SampleStateQuery", "SAMPLE_STATE_QUERY", fields)


def decode_state(protocol, data):
    """核对状态信封后读取场景发布的模拟步和统计。"""
    envelope = protocol.decode("Envelope", data)
    if (
        envelope.get("protocol_id") != "1"
        or envelope.get("message_type") != "PUBLISHED_STATE"
    ):
        raise RuntimeError(f"unexpected state envelope: {envelope}")
    payload = ast.literal_eval("b" + envelope["payload"])
    if int(envelope["payload_length"]) != len(payload):
        raise RuntimeError("wrong published state length")
    return protocol.decode("PublishedState", payload)


def read_state(protocol, connection):
    """从状态查询所用的同一 TLS 连接接收一帧。"""
    length, = struct.unpack("!I", read_exact(connection, 4))
    if not 0 < length <= 65536:
        raise RuntimeError(f"invalid state frame length: {length}")
    return decode_state(protocol, read_exact(connection, length))


def query_state(protocol, connection, token, query_id):
    """网关通道启动期间沿用原请求号等候首个场景快照。"""
    deadline = time.monotonic() + 4
    frame = framed(state_request(protocol, token, query_id))
    while True:
        connection.sendall(frame)
        state = read_state(protocol, connection)
        if state.get("query_id") != str(query_id):
            raise RuntimeError(f"wrong state query: {state}")
        if state.get("status") != "STATE_BUSY":
            return state
        if time.monotonic() >= deadline:
            raise RuntimeError("ordinary state channel did not become ready")


def verify_state(root, port, token, protocol, driver):
    """从同时在线的两个 TCP 客户端和一个 QUIC 客户端读取已提交快照。"""

    def expect(state, query_id):
        if (
            state.get("status") != "STATE_AVAILABLE"
            or state.get("query_id") != str(query_id)
            or state.get("space_id") != "101"
            or state.get("entities") != "1"
            or int(state.get("inputs", 0)) < 3
            or int(state.get("server_tick", 0)) < 1
        ):
            raise RuntimeError(f"unexpected published state for {query_id}: {state}")

    with connect(root, port, "localhost") as first, connect(
        root, port, "localhost"
    ) as second:
        expect(query_state(protocol, first, token, 91), 91)

        # 两条连接上的同号请求都应收到回复；随后用不同编号检查回送对象。
        for left, right in [(92, 92), (93, 94)]:
            left_frame = framed(state_request(protocol, token, left))
            right_frame = framed(state_request(protocol, token, right))
            first.sendall(left_frame)
            second.sendall(right_frame)
            expect(read_state(protocol, first), left)
            expect(read_state(protocol, second), right)

        second.sendall(framed(state_request(protocol, bytes(32), 95)))
        rejected = read_state(protocol, second)
        if rejected.get("status") != "STATE_REJECTED" or "entities" in rejected:
            raise RuntimeError(f"invalid credential disclosed state: {rejected}")

    result = run_quic(driver, port, root / "ca.crt", state_request(protocol, token, 96), "datagram")
    result.check_returncode()
    expect(decode_state(protocol, result.stdout), 96)
