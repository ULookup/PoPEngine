-- 摘要唯一约束隔离 Redis 切主恢复的旧票。过期记录可按数据库时钟分批回收。
CREATE TABLE IF NOT EXISTS auth_ticket_consumption (
  digest BINARY(32) NOT NULL PRIMARY KEY,
  account_id BIGINT UNSIGNED NOT NULL,
  expires_at_unix_ms BIGINT UNSIGNED NOT NULL,
  INDEX auth_consumption_expiry (expires_at_unix_ms)
) ENGINE=InnoDB;
