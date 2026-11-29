-- 认证域持有账号和带盐的 Argon2id 编码，口令与原始票据不落表。
CREATE TABLE IF NOT EXISTS account (
  account_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
  password_hash VARCHAR(255) CHARACTER SET ascii COLLATE ascii_bin NOT NULL
) ENGINE=InnoDB;
