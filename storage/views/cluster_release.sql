-- 按发布号返回 Space 的规则、配置及决定序号。

CREATE OR REPLACE VIEW cluster_release AS
SELECT release_id, JSON_OBJECT(
  'release_id',release_id,'decision_seq',decision_seq,'space',space_id,'ruleset',ruleset_id,
  'config',config_id,'package',package_name) AS result
FROM space_release;
