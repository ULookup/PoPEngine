"""通过两个实际网关验证市场角色身份、订单结果查询与角色资产交割。"""

from data_recovery import retry
from public_client import public_call, select_character
from realtime_integration import require


def check_market(tcp_client, ports, issue, sql):
    """两个网关分别连接奇数与偶数角色的 Player，完成一笔跨库交易后核对双方流水。"""
    sql("INSERT INTO market_policy(item_id,currency_id,individual,min_price,max_price,max_quantity) "
        "VALUES(71,1,FALSE,1,100,10); "
        "INSERT INTO market_player_1.asset_balance VALUES(501,'ITEM',71,6);"
        "INSERT INTO phase6_player.asset_balance VALUES(502,'CURRENCY',1,20);")
    with tcp_client(ports[0]) as seller, tcp_client(ports[1]) as buyer:
        for client, char, account in [(seller, 501, 11), (buyer, 502, 12)]:
            require(client.bind(issue(account)) == "SESSION_READY", "市场账号绑定失败")
            select_character(client, char, 2)
        offer = dict(action="CREATE", request_id=901, item_id=71, quantity=2, currency_id=1, price=7)
        created = public_call(seller, 3, "market", offer)
        order = created["orders"][0]["order_id"]
        query = dict(action="QUERY", order_id=order)
        retry("等待托管", lambda: public_call(seller, 4, "market", query)["orders"][0]["state"] == "LISTED")
        require(public_call(seller, 5, "market", offer)["orders"][0]["order_id"] == order,
                "创建请求重试生成了新订单")
        result = public_call(buyer, 6, "market", dict(action="BUY", request_id=902, order_id=order))
        require(result.get("code") == "OK", f"购买拒绝 {result}")
        retry("双方持久结算", lambda: public_call(buyer, 7, "market", query)["orders"][0]["state"]
              == "COMPLETED")
        def balances(db, who):
            return sql(f"SELECT GROUP_CONCAT(CONCAT(asset_kind,'=',quantity) ORDER BY asset_kind) "
                       f"FROM {db}.asset_balance WHERE character_id={who}")

        seller_balance = balances("market_player_1", 501)
        buyer_balance = balances("phase6_player", 502)
        require(seller_balance == "CURRENCY=7,ITEM=4" and buyer_balance == "CURRENCY=13,ITEM=2",
                f"跨库结算余额错误 seller={seller_balance} buyer={buyer_balance}")
        changed = sql(f"SELECT COUNT(*) FROM market_player_1.market_asset_ledger "
                      f"WHERE trade='{order}' AND actor=501 AND stage IN ('PREPARE','COMMIT');"
                      f"SELECT COUNT(*) FROM phase6_player.market_asset_ledger "
                      f"WHERE trade='{order}' AND actor=502 AND stage IN ('PREPARE','COMMIT')")
        require(changed.splitlines() == ["2", "2"], f"两库的预留和交割流水数错误 {changed!r}")
        owners = sql("SELECT owner_instance_id FROM market_player_1.player_owner_guard WHERE character_id=501;"
                     "SELECT owner_instance_id FROM phase6_player.player_owner_guard WHERE character_id=502").splitlines()
        require(len(owners) == 2 and owners[0] != owners[1], "两名角色没有绑定到不同的 Player 实例")
        print(f"双网关、双 Player、双角色库成交 {order}，卖方 {seller_balance}，买方 {buyer_balance}", flush=True)
