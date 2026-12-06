-- 在已有准入表的世界主库安装社交、在线频道与匹配。每个过程由已认证的 Platform 工作线程调用。
CREATE TABLE IF NOT EXISTS community_actor (
  character_id BIGINT UNSIGNED PRIMARY KEY
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_relation (
  source_id BIGINT UNSIGNED NOT NULL, target_id BIGINT UNSIGNED NOT NULL,
  wants_friend BOOLEAN NOT NULL DEFAULT FALSE, blocked BOOLEAN NOT NULL DEFAULT FALSE,
  PRIMARY KEY(source_id,target_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_group (
  group_id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  kind ENUM('PARTY','GUILD') NOT NULL, leader_id BIGINT UNSIGNED NOT NULL,
  last_message BIGINT UNSIGNED NOT NULL DEFAULT 0
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_member (
  group_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  kind ENUM('PARTY','GUILD') NOT NULL,
  PRIMARY KEY(group_id,character_id), UNIQUE(character_id,kind),
  FOREIGN KEY(group_id) REFERENCES community_group(group_id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_invite (
  group_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(group_id,character_id), INDEX(character_id,group_id),
  FOREIGN KEY(group_id) REFERENCES community_group(group_id) ON DELETE CASCADE
) ENGINE=InnoDB;

-- 每条订阅归属某次物理连接。消息只保留短窗口，新订阅的首个游标取当前末尾。
CREATE TABLE IF NOT EXISTS community_subscription (
  group_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  connection_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  confirmed BIGINT UNSIGNED NOT NULL, sent BIGINT UNSIGNED NOT NULL,
  expires_at DATETIME(6) NOT NULL,
  window_started DATETIME(6) NOT NULL, sent_in_window INT UNSIGNED NOT NULL DEFAULT 0,
  PRIMARY KEY(group_id,character_id), INDEX(character_id,connection_id),
  FOREIGN KEY(group_id,character_id)
    REFERENCES community_member(group_id,character_id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_message (
  group_id BIGINT UNSIGNED NOT NULL, seq BIGINT UNSIGNED NOT NULL,
  sender_id BIGINT UNSIGNED NOT NULL, body VARCHAR(512) CHARACTER SET utf8mb4 NOT NULL,
  PRIMARY KEY(group_id,seq),
  FOREIGN KEY(group_id) REFERENCES community_group(group_id) ON DELETE CASCADE
) ENGINE=InnoDB;

-- 游戏登记队列、所需人数和目标 Space。受限队列允许游戏按自己的规则授权角色。
CREATE TABLE IF NOT EXISTS community_queue (
  queue_id BIGINT UNSIGNED PRIMARY KEY, space_id BIGINT UNSIGNED NOT NULL,
  required_players INT UNSIGNED NOT NULL, require_eligibility BOOLEAN NOT NULL DEFAULT FALSE,
  FOREIGN KEY(space_id) REFERENCES admission_space(space_id),
  CHECK(required_players>0)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_eligible (
  queue_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  PRIMARY KEY(queue_id,character_id),
  FOREIGN KEY(queue_id) REFERENCES community_queue(queue_id) ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_match (
  match_id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  queue_id BIGINT UNSIGNED NOT NULL, space_id BIGINT UNSIGNED NOT NULL,
  state ENUM('OFFERED','RESERVING','RESERVED','CANCELLING','CANCELLED') NOT NULL,
  retry_at DATETIME(6), reason VARCHAR(64) NOT NULL DEFAULT '',
  INDEX(state,retry_at),
  FOREIGN KEY(queue_id) REFERENCES community_queue(queue_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_ticket (
  ticket_id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY,
  queue_id BIGINT UNSIGNED NOT NULL, party_id BIGINT UNSIGNED NOT NULL,
  leader_id BIGINT UNSIGNED NOT NULL, member_count INT UNSIGNED NOT NULL,
  match_id BIGINT UNSIGNED, cancelled BOOLEAN NOT NULL DEFAULT FALSE,
  INDEX(queue_id,cancelled,match_id,ticket_id), INDEX(match_id),
  FOREIGN KEY(queue_id) REFERENCES community_queue(queue_id),
  FOREIGN KEY(match_id) REFERENCES community_match(match_id)
) ENGINE=InnoDB;

-- 入队时冻结队伍成员快照。角色只在有效匹配中占用一个名额。
CREATE TABLE IF NOT EXISTS community_applicant (
  ticket_id BIGINT UNSIGNED NOT NULL, character_id BIGINT UNSIGNED NOT NULL,
  accepted BOOLEAN NOT NULL DEFAULT FALSE, active BOOLEAN NOT NULL DEFAULT TRUE,
  active_character BIGINT UNSIGNED GENERATED ALWAYS AS (IF(active,character_id,NULL)) STORED,
  PRIMARY KEY(ticket_id,character_id), UNIQUE(active_character), INDEX(character_id,ticket_id),
  FOREIGN KEY(ticket_id) REFERENCES community_ticket(ticket_id)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS community_operation (
  character_id BIGINT UNSIGNED NOT NULL, request_id BIGINT UNSIGNED NOT NULL,
  arguments JSON NOT NULL, outcome JSON NOT NULL,
  PRIMARY KEY(character_id,request_id)
) ENGINE=InnoDB;

SOURCE storage/procedures/community_social.sql
SOURCE storage/procedures/community_chat.sql
SOURCE storage/procedures/community_match.sql
SOURCE storage/procedures/community_seats.sql
SOURCE storage/procedures/community_command.sql
