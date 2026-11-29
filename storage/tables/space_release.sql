-- 记录 Space 的规则发布决定、包名及单调决定序号。

CREATE TABLE IF NOT EXISTS space_release (
  decision_seq BIGINT UNSIGNED NOT NULL AUTO_INCREMENT UNIQUE,
  release_id VARCHAR(96) PRIMARY KEY,
  space_id BIGINT UNSIGNED NOT NULL,
  ruleset_id BIGINT UNSIGNED NOT NULL,
  config_id BIGINT UNSIGNED NOT NULL,
  package_name VARCHAR(128) NOT NULL,
  FOREIGN KEY(space_id) REFERENCES space_guard(space_id)
) ENGINE=InnoDB DEFAULT CHARSET=ascii COLLATE=ascii_bin;
