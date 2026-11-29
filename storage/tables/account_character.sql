-- 账号域维护全局角色目录，Player 选角时再由角色分片复核归属。
CREATE TABLE IF NOT EXISTS account_character (
  account_id BIGINT UNSIGNED NOT NULL,
  character_id BIGINT UNSIGNED NOT NULL PRIMARY KEY,
  INDEX account_characters (account_id),
  FOREIGN KEY (account_id) REFERENCES account (account_id)
) ENGINE=InnoDB;
