"""在隔离 Redis Cluster 重放切主前的票据值，核对账号库的首次消费约束。"""

import hashlib
import time


def check_restored_ticket(ticket, region, redis, bind_once):
    """redis(*args) 执行 redis-cli -c，bind_once(ticket) 以新连接返回授权布尔值。"""
    digest = hashlib.sha256(bytes.fromhex(ticket)).hexdigest()
    key = f"pop:auth:{region}:{digest}"
    old_value = redis("GET", key).strip()
    ttl_ms = int(redis("PTTL", key))
    if not old_value or ttl_ms <= 0:
        raise AssertionError("issued ticket was missing before consumption")
    expires_at_ms = int(old_value.split("/", 1)[1])
    if not bind_once(ticket):
        raise AssertionError("initial ticket consumption failed")
    if int(redis("EXISTS", key)) != 0:
        raise AssertionError("consumption left the issued ticket in Redis")

    # 恢复旧键模拟提升落后副本。绝对到期时间随原值保留，主库仍可辨认原摘要。
    if redis("SET", key, old_value, "PX", str(ttl_ms)).strip() != "OK":
        raise AssertionError("could not restore the pre-consumption Redis value")
    if int(redis("EXISTS", key)) != 1:
        raise AssertionError("restored ticket was not visible on the Redis primary")
    if bind_once(ticket):
        raise AssertionError("restored ticket granted a second identity")
    if time.time_ns() // 1_000_000 >= expires_at_ms:
        raise AssertionError("ticket expired during replay, result is inconclusive")
    if int(redis("EXISTS", key)) != 0:
        raise AssertionError("second bind did not reach Redis consumption")
