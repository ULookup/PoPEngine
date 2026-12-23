"""通过正式会话选择角色，经可靠业务通道调用三个协议域，独立读取频道推送。"""

import json
import os
import subprocess

from realtime_integration import framed, quoted, require


def select_character(client, character, rid):
    """选角完成时即可组队，结果中不应该有场景路由。"""
    client.send("SelectCharacter", "SELECT_CHARACTER", f"request_id: {rid} character_id: {character}")
    result = client.result(rid)
    require(result.get("status") == "SESSION_READY" and
            result.get("character_id") == str(character) and
            int(result.get("session_epoch", 0)) > 0 and "space_id" not in result,
            f"选角结果错误 {result}")
    return result


def codec(mode, data):
    """转换使用本构建所用 Protobuf 版本，避免 Python 包与生成器版本绑定。"""
    return subprocess.run([os.environ["POP_TEST_BUSINESS_CODEC"], mode], input=data,
                          capture_output=True, check=True, timeout=5).stdout


def read_reply(client):
    """检查应答所在通道，并提取带调用号的业务结果或主动消息。"""
    channel, kind, data = client.packet()
    require(kind in ("PUBLIC_RESULT", "CHAT_RESULT"), f"意外的公共业务信封 {kind}")
    expected = b"C" if client.quic and kind == "CHAT_RESULT" else b"S"
    require(channel == expected, f"业务回复通道错误 {kind} {channel}")
    return json.loads(codec("decode", data))


def read_chat(client):
    """返回一个已在线收到的频道推送，保留与其他回执交错时的顺序。"""
    queue = getattr(client, "chat_pushes", None)
    if queue:
        return queue.pop(0)
    reply = read_reply(client)
    require("request_id" not in reply and reply.get("code") == "DONE", f"意外推送 {reply}")
    return reply["community"]


def public_call(client, rid, domain, command_dict, *, chat=False, expected="DONE"):
    """以本连接已选角色请求，应用层幂等键来自具体命令。"""
    payload = codec("encode", json.dumps(dict(request_id=rid, **{domain: command_dict})).encode())
    kind = "CHAT_COMMAND" if chat else "PUBLIC_COMMAND"
    fields = (f"protocol_id: 1 message_type: {kind} receipt_id: {client.receipt(kind)} payload_length: {len(payload)} "
              f"payload: {quoted(payload)}")
    frame = client.protocol.convert("encode", "Envelope", fields.encode())
    if client.quic:
        client.transport.send(b"C" if chat else b"S", frame)
    else:
        client.transport.sendall(framed(frame))
    while True:
        reply = read_reply(client)
        if "request_id" not in reply:
            event = reply.get("community", {})
            if event.get("reason") == "subscription_closed":
                if not hasattr(client, "closed_channels"):
                    client.closed_channels = []
                client.closed_channels.append(event["group_id"])
                continue
            require(event.get("messages"), f"意外推送 {reply}")
            if not hasattr(client, "chat_pushes"):
                client.chat_pushes = []
            client.chat_pushes.append(reply["community"])
            continue
        require(reply["request_id"] == str(rid) and reply.get("code", "UNKNOWN") == expected,
                f"请求 {rid} 的结果错误 {reply}")
        return reply.get(domain, {})

def check_selection(tcp_client, ports, issue):
    """选角必须属于认证账号，新连接接替后旧连接的公共命令和首次入场都失效。"""
    with tcp_client(ports[0]) as original, tcp_client(ports[1]) as replacement:
        require(original.bind(issue(11)) == "SESSION_READY", "初始账号认证失败")
        original.send("SelectCharacter", "SELECT_CHARACTER", "request_id: 2 character_id: 502")
        require(original.result(2).get("status") == "SESSION_REJECTED", "选中了其他账号的角色")
        first = select_character(original, 503, 3)
        require(select_character(original, 503, 3) == first, "同连接选角重试更换了会话代次")
        require(replacement.bind(issue(11)) == "SESSION_READY", "接替账号认证失败")
        current = select_character(replacement, 503, 4)
        require(int(current["session_epoch"]) > int(first["session_epoch"]), "接替后代次未推进")
        public_call(original, 5, "community", dict(kind="QUERY_RELATION", request_id=5,
                    target_id=501), expected="REJECTED")
        require(original.enter(503, 6).get("status") == "SESSION_REJECTED", "旧连接仍可申请席位")
