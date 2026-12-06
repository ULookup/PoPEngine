"""通过两个正式 Gateway 验证选角后的关系、在线频道、匹配及权威席位。"""

from data_recovery import retry
from public_client import public_call, read_chat, select_character
from realtime_integration import SPACE, require


def community(client, rid, kind, expected="OK", **fields):
    """使用调用者的正式连接，拒绝或成功均以服务返回的域状态为准。"""
    chat = kind in ("JOIN_CHANNEL", "LEAVE_CHANNEL", "SEND_MESSAGE")
    result = public_call(client, rid, "community", dict(
        kind=kind, request_id=rid, **fields), chat=chat)
    require(result.get("status") == expected, f"{kind} 期望 {expected}，收到 {result}")
    return result


def selected(client, issue, account, character, rid):
    """认证并独立选角，尚未创建 Avatar 或预约席位。"""
    require(client.bind(issue(account)) == "SESSION_READY", "账号绑定失败")
    result = select_character(client, character, rid)
    require(result.get("status") == "SESSION_READY" and
            int(result["character_id"]) == character, f"选角失败 {result}")


def check_message(client, body):
    """等待可靠流的下一条在线分发，检查漏失、错投以及离线补发。"""
    notice = read_chat(client)
    messages = [item["text"] for item in notice.get("messages", [])]
    require(messages == [body], f"期望在线消息 {body!r}，收到 {messages!r}")


def check_community(tcp_client, ports, issue, sql, quic_client):
    """经 QUIC 和 TCP 双网关验证取消归还、重新预约、首次入场和最终席位。"""
    sql(f"INSERT INTO community_queue VALUES(1,{SPACE},2,TRUE);"
        "INSERT INTO community_eligible VALUES(1,501),(1,502),(1,503);"
        f"DELETE FROM admission_grant WHERE space_id={SPACE} AND character_id=502;"
        f"INSERT INTO admission_grant VALUES({SPACE},503)")
    # 单人先在两人队列等待。随后完整队伍必须能独立成局，不能被队首堵住。
    with tcp_client(ports[1]) as solo:
        selected(solo, issue, 11, 503, 90)
        queued = community(solo, 91, "ENQUEUE", queue_id=1)
        require(queued["state"] == "QUEUED", f"一人提前组局 {queued}")
    with quic_client(ports[0]) as first:
        selected(first, issue, 11, 501, 100)
        with tcp_client(ports[1]) as second:
            selected(second, issue, 12, 502, 101)
            require(sql("SELECT COUNT(*) FROM admission_seat") == "0", "选角占用了世界席位")
            community(first, 110, "ADD_FRIEND", target_id=502)
            relation = community(second, 110, "ADD_FRIEND", target_id=501)
            require(relation["state"] == "FRIENDS", f"双向好友关系未生效 {relation}")
            group = community(first, 111, "CREATE_GROUP", group_kind="PARTY")["group_id"]
            community(second, 112, "JOIN_GROUP", expected="REJECTED", group_id=group)
            community(first, 113, "INVITE_MEMBER", target_id=502, group_id=group)
            invitations = community(second, 113, "QUERY_GROUP", group_kind="PARTY")
            require(invitations.get("invited_groups") == [group], f"队员未看到自己的邀请 {invitations}")
            community(second, 114, "JOIN_GROUP", group_id=invitations["invited_groups"][0])

            guild = community(first, 200, "CREATE_GROUP", group_kind="GUILD")["group_id"]
            community(first, 201, "INVITE_MEMBER", target_id=502, group_id=guild)
            joined = community(second, 202, "JOIN_GROUP", group_id=guild)
            party = community(second, 203, "QUERY_GROUP", group_kind="PARTY")
            require(joined.get("group_id") == guild and party.get("group_id") == group,
                    f"加入公会后两类成员关系错误 {joined} / {party}")
            community(second, 204, "LEAVE_GROUP", group_id=guild)
            former = community(second, 205, "QUERY_GROUP", group_id=guild, expected="REJECTED")
            party = community(second, 206, "QUERY_GROUP", group_id=group)
            require(former.get("reason") == "not_a_member" and int(party["members"]) == 2,
                    f"退出公会后成员权限或原队伍人数错误 {former} / {party}")

            community(first, 115, "JOIN_CHANNEL", group_id=group)
            community(second, 115, "JOIN_CHANNEL", group_id=group)
            community(first, 116, "SEND_MESSAGE", group_id=group, text="两端在线")
            check_message(first, "两端在线")
            check_message(second, "两端在线")

        community(first, 117, "SEND_MESSAGE", group_id=group, text="离线期间")
        check_message(first, "离线期间")
        with tcp_client(ports[1]) as second:
            selected(second, issue, 12, 502, 120)
            community(second, 121, "JOIN_CHANNEL", group_id=group)
            community(first, 122, "SEND_MESSAGE", group_id=group, text="重新加入")
            check_message(first, "重新加入")
            check_message(second, "重新加入")

            community(second, 123, "LEAVE_GROUP", group_id=group)
            community(second, 124, "SEND_MESSAGE", expected="REJECTED", group_id=group, text="无权发言")
            receipt = community(first, 125, "SEND_MESSAGE", group_id=group, text="仅组内可见")
            require(int(receipt["recipients"]) == 1, f"被撤权的成员仍收到分发 {receipt}")
            check_message(first, "仅组内可见")
            sql(f"UPDATE community_subscription SET expires_at=NOW(6) "
                f"WHERE character_id=501 AND group_id={int(group)}")
            closed = read_chat(first)
            require(closed.get("reason") == "subscription_closed" and
                    closed.get("group_id") == group and not closed.get("messages"),
                    f"在线窗口失效后没有得到关闭通知 {closed}")
            community(first, 129, "JOIN_CHANNEL", group_id=group)
            community(first, 126, "LEAVE_CHANNEL", group_id=group)
            community(first, 127, "INVITE_MEMBER", target_id=502, group_id=group)
            community(second, 128, "JOIN_GROUP", group_id=group)

            def wait_state(rid, ticket, expected):
                """等待 Control 持久确认，暂时受理或正在释放均不能作为终态。"""
                def confirmed():
                    result = community(first, rid, "QUERY_MATCH", ticket_id=ticket)
                    return result["state"] == expected

                retry(f"匹配 {ticket} 进入 {expected}", confirmed, timeout=12)
                return community(first, rid, "QUERY_MATCH", ticket_id=ticket)

            def reserve(rid, expected="RESERVED"):
                """队长报名、成员逐个确认，按原申请可查询全组结果。"""
                applied = community(first, rid, "ENQUEUE", group_id=group, queue_id=1)
                repeated = community(first, rid, "ENQUEUE", group_id=group, queue_id=1)
                require(applied == repeated, f"重试改变原匹配 {applied} / {repeated}")
                ticket = applied["ticket_id"]
                first_accept = community(first, rid + 1, "ACCEPT_MATCH", ticket_id=ticket)
                require(first_accept["state"] == "OFFERED", "未等到队友接受就预约了席位")
                offer = community(second, rid, "QUERY_MATCH")
                require(offer.get("ticket_id") == ticket, f"队员未发现本人匹配邀请 {offer}")
                accepted = community(second, rid + 1, "ACCEPT_MATCH", ticket_id=offer["ticket_id"])
                require(accepted["state"] == "RESERVING", f"Match 跳过 Control 确认 {accepted}")
                ready = wait_state(rid + 2, ticket, expected)
                if expected == "RESERVED":
                    require(int(ready["space_id"]) == SPACE, f"预约错误 Space {ready}")
                else:
                    require(ready["reason"] == "space_grant_required", f"准入拒绝原因错误 {ready}")
                return ticket, ready.get("match_id")

            reserve(130, "CANCELLED")
            sql(f"INSERT INTO admission_grant VALUES({SPACE},502)")
            previous, cancelled_match = reserve(140)
            community(second, 142, "CANCEL_MATCH", ticket_id=previous)
            cancelled = wait_state(143, previous, "CANCELLED")
            require(cancelled["state"] == "CANCELLED" and
                    sql("SELECT COUNT(*) FROM admission_match_seat WHERE state='HELD'") == "0",
                    f"取消后容量仍被占用 {cancelled}")
            def enter_match(client, character, rid, match_id):
                """保留匹配号进入预约，撤销的旧组局不能退化为普通入场。"""
                client.send("EnterWorld", "ENTER_WORLD",
                            f"request_id: {rid} character_id: {character} space_id: {SPACE} "
                            f"match_id: {match_id}")
                return client.result(rid)

            stale = enter_match(first, 501, 146, cancelled_match)
            require(stale.get("status") == "SESSION_REJECTED" and
                    sql("SELECT reason FROM phase6_player.player_entry_request WHERE "
                        "character_id=501 AND request_id=146") == "match_reservation_mismatch",
                    f"已撤销的匹配入场仍被执行 {stale}")
            ticket, match_id = reserve(150)
            with tcp_client(ports[1]) as solo:
                selected(solo, issue, 11, 503, 151)
                full = solo.enter(503, 152)
                require(full.get("status") == "SESSION_REJECTED" and
                        sql("SELECT reason FROM phase6_player.player_entry_request WHERE "
                            "character_id=503 AND request_id=152") == "space_full",
                        f"普通入场越过了已有的整组预约 {full}")
            for client, character, rid in ((first, 501, 160), (second, 502, 170)):
                entered = enter_match(client, character, rid, match_id)
                require(entered.get("status") == "SESSION_READY", f"匹配入场失败 {entered}")
                client.sample(rid)
                state = community(client, rid + 1, "QUERY_MATCH", ticket_id=ticket)
                require(state["state"] == "ENTERED", f"匹配没有反映入场结果 {state}")
                if character == 501:
                    refused = community(first, rid + 2, "CANCEL_MATCH", expected="REJECTED",
                                        ticket_id=ticket)
                    require(refused["reason"] == "no_unused_reservation",
                            f"已入场成员仍可取消队友预约 {refused}")
            require(sql("SELECT COUNT(*) FROM admission_seat WHERE state='ACTIVE'") == "2",
                    "两名已入场角色与权威席位数不符")
    print("双网关选角、频道撤权与重连、整队预约取消、两名角色首次入场均已验证")
