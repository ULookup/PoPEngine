"""通过正式 Gateway 检查赛季迟到积分、Redis 缺页恢复与角色邮件领取。"""

import os
import subprocess

from data_recovery import retry
from public_client import public_call, select_character
from realtime_integration import require


def check_season(tcp_client, ports, issue, sql, redis, root, build, authority_port):
    """使用独立游戏证书提交积分，两个角色仅经 Gateway 查询榜单和领取邮件。"""
    driver = build / "services/season/season_authority_driver"

    def game(command, expected="ok", identity="season-game"):
        """只把业务结果输出为断言，命令由已验证的服务身份提交。"""
        reply = subprocess.run(
            [driver, f"127.0.0.1:{authority_port}", root / "ca.crt",
             root / f"{identity}.crt", root / f"{identity}.key"],
            input=command, text=True, capture_output=True, timeout=6, check=True,
        ).stdout.strip()
        require(reply == expected, f"赛季管理调用期望 {expected}，得到 {reply}")

    game('period_id:101 open { sources:1 sources:2 prizes { rank:1 kind:"ITEM" '
         'asset:77 quantity:3 body:"win" expires:4102444800 }}')
    game('period_id:101 score { source:1 sequence:1 character:501 delta:99 }',
         expected="denied", identity="gateway")
    game('period_id:101 score { source:1 sequence:1 character:501 delta:10 }')
    game('period_id:101 score { source:2 sequence:2 character:502 delta:1 }')
    game('period_id:101 cutoff { source:1 last_sequence:1 }')
    game('period_id:101 cutoff { source:2 last_sequence:2 }')
    game("period_id:101 close {}", expected="CLOSING")
    with tcp_client(ports[0]) as first, tcp_client(ports[1]) as second:
        for client, account, who in [(first, 11, 501), (second, 12, 502)]:
            require(client.bind(issue(account)) == "SESSION_READY", "赛季角色认证失败")
            select_character(client, who, 1)

        def query(client, rid, kind, **args):
            return public_call(client, rid, "season", dict(command=kind, **args))

        scores = query(second, 2, "QUERY_RANK", period_id=101)
        require(scores.get("period_state") == "CLOSING" and
                scores["ranks"][0]["character_id"] == "501", f"封榜等待状态错误 {scores}")
        # 第一季缺序号时，后台仍可选中第二季已到齐的来源并完成封榜。
        game('period_id:102 open { sources:3 }')
        game("period_id:102 close {}", expected="CLOSING")
        game("period_id:102 cutoff { source:3 last_sequence:0 }")
        retry("其他就绪的空赛季完成封榜", lambda:
              sql("SELECT state FROM season_period WHERE period_id=102") == "SEALED")
        for _ in range(2):
            game("period_id:101 score { source:2 sequence:1 character:502 delta:11 }")
        retry("迟到积分计入封榜", lambda: sql("SELECT state FROM season_period WHERE period_id=101") == "SEALED")
        ranked = query(second, 3, "QUERY_RANK", period_id=101)
        require(ranked["ranks"][0] == dict(rank="1", character_id="502", score="12"),
                f"冻结名次错误 {ranked}")
        rev = sql("SELECT revision FROM season_period WHERE period_id=101")
        key = f"pop:rank:{os.environ['POP_WORLD']}:101:0:{rev}"
        require(redis("DEL", key) == "1", "排行榜没有建立 Redis 读视图")
        require(query(second, 4, "QUERY_RANK", period_id=101) == ranked and redis("EXISTS", key) == "1",
                "榜单缺页后未从持久结果重建")
        retry("角色确认接收奖励授权", lambda:
              sql("SELECT COUNT(*) FROM season_mail WHERE character_id=502 AND state='ready'") == "1")
        result = query(second, 5, "QUERY_SETTLEMENT", period_id=101)
        grant = result["mail"][0]["grant_id"]
        require(result["period_state"] == "SEALED" and result["mail"][0]["quantity"] == "3",
                f"赛季奖励错误 {result}")
        require(result["reward_id"] == grant and result["reward_state"] == "ready",
                "封存奖励与邮件授权标识不一致")
        # 注入两个非法回执，分别使用错误来源桶与错误授权凭据。
        forged = (f"SET @event=JSON_OBJECT('who',502,'kind','claimed','id','{grant}',"
                  f"'receipt',(SELECT receipt_key FROM season_mail WHERE grant_id='{grant}'));")
        require(sql(forged + "CALL pop_season_display(JSON_OBJECT('shard',1,'event',CAST(@event AS JSON)),2)") == "invalid",
                "其他角色桶的确认改变了邮件展示")
        require(sql(forged + "CALL pop_season_display(JSON_OBJECT('shard',0,'event',"
                    "JSON_SET(CAST(@event AS JSON),'$.receipt',REPEAT('0',64))),2)") == "invalid",
                "公开授权号足以伪造领取结果")
        require(query(first, 6, "QUERY_GRANT", grant_id=grant)["status"] == "missing",
                "其他角色可读邮件")
        sql("DELETE FROM admission_grant WHERE character_id=502")
        require(second.enter(502, 80).get("status") == "SESSION_REJECTED", "缺少准入授权仍可入场")
        claimed = query(second, 7, "CLAIM_MAIL", grant_id=grant, request_id=91)
        again = query(second, 8, "CLAIM_MAIL", grant_id=grant, request_id=91)
        require(claimed == again and claimed["status"] == "claimed" and claimed["balance_after"] == "3",
                f"同一附件重复领取结果错误 {claimed}, {again}")
        require(sql("USE phase6_player; SELECT COUNT(*) FROM asset_ledger WHERE character_id=502 "
                    "AND effect_kind='REWARD' AND asset_id=77") == "1", "奖励重复入账")
        retry("领取事实更新邮件展示", lambda:
              query(second, 9, "QUERY_GRANT", grant_id=grant)["mail"][0]["state"] == "claimed")
        # 只在隔离库挂起此授权的投递，让真实撤销先抵达角色分片。
        tombstone = 'a' * 32
        sql("CREATE TRIGGER delay_one_install BEFORE INSERT ON season_event FOR EACH ROW "
            f"SET NEW.due_at=IF(NEW.event_id='install:{tombstone}',DATE_ADD(NOW(),INTERVAL 1 DAY),NEW.due_at)")
        game(f'create_mail {{ grant_id:"{tombstone}" character:502 body:"revoked" '
             'kind:"ITEM" asset:77 quantity:2 expires:4102444800 }')
        game(f'revoke {{ grant_id:"{tombstone}" }}')
        retry("撤销先于安装提交", lambda:
              sql(f"SELECT state FROM season_mail WHERE grant_id='{tombstone}'") == "revoked")
        sql(f"UPDATE season_event SET due_at=NOW(6) WHERE event_id='install:{tombstone}'")
        retry("让原授权通过 Broker 重投", lambda:
              sql(f"SELECT state FROM season_event WHERE event_id='install:{tombstone}'") == "SENT")
        retry("角色分片收到后到的安装事件", lambda:
              sql(f"SELECT COUNT(*) FROM phase6_player.season_inbox WHERE event_id='install:{tombstone}'") == "1")
        require(query(second, 10, "CLAIM_MAIL", grant_id=tombstone, request_id=92)["status"] == "revoked",
                "后到的授权使已撤销附件复活")
        require(len(query(second, 11, "LIST_MAIL")["mail"]) == 2, "邮件列表缺少已处理邮件")
        game("period_id:101 close {}", expected="SEALED")
        require(sql("SELECT COUNT(*) FROM season_award WHERE period_id=101") == "1",
                "重试封榜后生成重复奖励")
        print("两来源齐备后角色 502 以 12 分封榜第一，Redis 缺页重建，附件 3 件只入账一次")
