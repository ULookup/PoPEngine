"""用已入场的两个无界面客户端验证离散动作、本人预测校正与远端插值。"""

from math import dist
import time

from realtime_integration import require


def action(client, request, ability, target=None, deadline=0, channel=b"S", original=None):
    """客户端仅指定意图，发起者、会话及 Space 均来自 Gateway 可信绑定。"""
    # 原号重发保留首次发起时刻，包括重连后查询旧动作的尝试。
    if original is not None:
        client.action_times[request] = original.action_times[request]
    elif request not in client.action_times:
        client.action_times[request] = client.clock.fields()
    fields = (f"request_id: {request} action_id: {ability} expires_at_unix_ms: {deadline} "
              f"{client.action_times[request]}")
    if target:
        fields += (f" target_entity_id: {target['entity_id']}"
                   f" target_generation: {target['entity_generation']}")
    client.send("PlayerAction", "PLAYER_ACTION", fields, channel)
    result = client.read("ACTION_RECEIPT", "ActionReceipt", reliable=True)
    require(result.get("request_id") == str(request), f"动作回执关联错误 {result}")
    return result


def samples(client, query):
    """读取实际已安装的基线或增量，并按实体索引对应的当前字段。"""
    return {int(block["entity_id"]): block for block in client.confirm(query)}


def check_actions(first, second, caster, target):
    """验证真实命中、重复消费抑制、脚本异常回滚与本人字段隔离。"""
    caster_id, target_id = int(caster["entity_id"]), int(target["entity_id"])
    require(action(first, 101, 1, target, channel=b"D").get("status") == "REJECTED",
            "QUIC 数据报承载了离散动作")
    require(action(first, 100, 1, target, deadline=1).get("status") == "EXPIRED",
            "过期的新动作产生了效果")
    hit = action(first, 101, 1, target)
    require(hit.get("status") == "APPLIED" and int(hit["server_tick"]) > 0,
            f"可靠动作未在权威 Tick 提交 {hit}")
    repeated = action(first, 101, 1, target, deadline=1)
    require(repeated == hit, f"原动作回执丢失后重试取得了不同结果 {repeated}")
    require(action(first, 101, 3).get("status") == "REJECTED",
            "同一请求号更改动作仍被受理")
    require(action(second, 101, 6, caster).get("status") == "REJECTED",
            "脚本异常被报告为提交成功")
    require(action(second, 102, 2).get("status") == "APPLIED",
            "TCP/TLS 客户端的独立动作未提交")
    local = samples(first, 201)
    remote = samples(second, 202)
    require(float(local[caster_id]["resource"]) == 96 and
            float(remote[target_id]["resource"]) == 98, f"技能资源错误 {local} {remote}")
    for blocks, other_id in ((local, target_id), (remote, caster_id)):
        require(float(blocks[target_id]["health"]) == 90 and
                float(blocks[caster_id]["health"]) == 100, f"权威生命值错误 {blocks}")
        require("resource" not in blocks[other_id] and "last_input_seq" not in blocks[other_id],
                f"复制了他人的私有状态 {blocks[other_id]}")
    return hit


def replay(position, pending, acknowledged):
    """从校正位置重演仍未确认的输入。测试规则的单步位移单位为米。"""
    remaining = [(seq, step) for seq, step in pending if seq > acknowledged]
    for _, step in remaining:
        position = tuple(a + b for a, b in zip(position, step))
    return position, remaining


def interpolate(early, late, render_tick):
    """在两个来自同一实体的权威步之间线性插值。"""
    t0, p0 = early
    t1, p1 = late
    require(t0 <= render_tick <= t1 and t1 > t0, "插值采样时间无效")
    fraction = (render_tick - t0) / (t1 - t0)
    return tuple(a + (b - a) * fraction for a, b in zip(p0, p1))


def check_motion(first, second, entity):
    """延迟处理一份真实快照，在已有更新输入时校正人为注入的本地预测偏差。"""
    query = 220
    remote = samples(second, query)[entity]
    early = int(remote["pose_tick"]), second.receiver.positions[entity]
    pending = [(1, (0, 0, 1))]
    require(first.move(1, "z").get("status") == "APPLIED", "第一条连续输入未提交")
    deadline = time.monotonic() + 4
    while True:
        query += 1
        remote = samples(second, query)[entity]
        late = int(remote["pose_tick"]), second.receiver.positions[entity]
        if late[0] > early[0] and late[1] != early[1]:
            break
        require(time.monotonic() < deadline, f"远端没有安装带 Tick 的移动 {early} {late}")
    midpoint = interpolate(early, late, (early[0] + late[0]) / 2)
    require(0 < dist(early[1], midpoint) < dist(early[1], late[1]),
            f"远端插值未经过两个权威位置之间 {early} {late} {midpoint}")

    query += 1
    correction = samples(first, query)[entity]
    authority = first.receiver.positions[entity]
    # 第二条输入已发出，客户端此时才处理前一份网络采样。
    # 向西离开东侧预置实体，保持随后重连的视野中只有两名测试角色。
    first.send_move(2, "X")
    pending.append((2, (-1, 0, 0)))
    wrong = (authority[0] + 9, authority[1], authority[2])
    predicted, _ = replay(wrong, pending, 0)
    corrected, pending = replay(authority, pending, int(correction["last_input_seq"]))
    require([seq for seq, _ in pending] == [2] and predicted != corrected and
            corrected == (authority[0] - 1, authority[1], authority[2]),
            f"校正后未按照权威水位重演 {correction} {pending} {corrected}")
    receipt = first.read("INPUT_RECEIPT", "InputReceipt")
    require(receipt.get("status") == "APPLIED" and receipt.get("input_seq") == "2",
            f"第二条输入未提交 {receipt}")
    query += 1
    final = samples(first, query)[entity]
    corrected, pending = replay(first.receiver.positions[entity], pending,
                                int(final["last_input_seq"]))
    require(not pending and corrected == first.receiver.positions[entity],
            f"已确认输入被再次重演 {final}")
    require(first.move(3, "0").get("status") == "APPLIED", "权威停车回执丢失")
    print(f"权威移动 input_seq={final['last_input_seq']} tick={final['pose_tick']} "
          f"远端插值区间={early[0]}..{late[0]}", flush=True)
