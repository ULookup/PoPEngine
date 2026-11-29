-- 在隔离恢复演练中追加兼容字段，保留旧写入方显式列清单的含义。
ALTER TABLE space_guard ADD COLUMN rollout_note VARCHAR(24) NULL;
