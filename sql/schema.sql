-- search-bot MySQL/MariaDB schema v3 (utf8mb4).
-- Apply once:  mysql -u root -p < sql/schema.sql
-- Existing v1/v2 installs: use sql/migrate-v1-v2.sql instead (it upgrades
-- to v3 despite its historical name).
CREATE DATABASE IF NOT EXISTS searchbot CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
USE searchbot;

CREATE TABLE IF NOT EXISTS pages (
  id             BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  url            VARCHAR(2048) NOT NULL,
  url_hash       CHAR(64) NOT NULL,
  final_url      VARCHAR(2048) NOT NULL,
  canonical      VARCHAR(2048) NOT NULL DEFAULT '',
  http_status    INT NOT NULL,
  title          TEXT,
  description    TEXT,
  extracted_text MEDIUMTEXT,
  content_hash   CHAR(64) NOT NULL,
  links_hash     CHAR(64) NOT NULL DEFAULT '',
  language       VARCHAR(16) NOT NULL DEFAULT '',
  simhash        BIGINT UNSIGNED NOT NULL DEFAULT 0,
  open_graph     TEXT,
  json_ld        MEDIUMTEXT,
  etag           VARCHAR(512) NOT NULL DEFAULT '',
  last_modified  VARCHAR(128) NOT NULL DEFAULT '',
  first_seen_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  last_seen_at   TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
                 ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  UNIQUE KEY uq_pages_url_hash (url_hash),
  KEY idx_pages_hash (content_hash),
  KEY idx_pages_simhash (simhash),
  KEY idx_pages_language (language),
  KEY idx_pages_last_seen (last_seen_at),
  FULLTEXT KEY ft_pages_text (title, description, extracted_text)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS links (
  id          BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  page_id     BIGINT UNSIGNED NOT NULL,
  href        VARCHAR(2048) NOT NULL,
  href_hash   CHAR(64) NOT NULL DEFAULT '',
  anchor_text TEXT,
  PRIMARY KEY (id),
  UNIQUE KEY uq_links_page_href (page_id, href_hash),
  KEY idx_links_href_hash (href_hash),
  CONSTRAINT fk_links_page FOREIGN KEY (page_id) REFERENCES pages(id)
    ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS fetches (
  id          BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  url         VARCHAR(2048) NOT NULL,
  url_hash    CHAR(64) NOT NULL DEFAULT '',
  http_status INT NOT NULL DEFAULT 0,
  error       TEXT,
  fetched_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  KEY idx_fetches_url_hash (url_hash),
  KEY idx_fetches_time (fetched_at)
) ENGINE=InnoDB;

-- Record the schema version last, after every table exists, so an
-- interrupted run never claims a version it did not finish applying.
-- The application refuses to open a database whose version is not v3.
CREATE TABLE IF NOT EXISTS schema_migrations (
  version INT NOT NULL PRIMARY KEY,
  applied_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
) ENGINE=InnoDB;
INSERT IGNORE INTO schema_migrations (version) VALUES (3);

-- Least-privilege application user (set a real password before use):
-- CREATE USER 'searchbot'@'localhost' IDENTIFIED BY 'change-me';
-- GRANT SELECT, INSERT, UPDATE, DELETE ON searchbot.* TO 'searchbot'@'localhost';
