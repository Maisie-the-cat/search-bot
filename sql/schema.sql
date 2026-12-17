-- search-bot MySQL/MariaDB schema (utf8mb4).
-- Apply once:  mysql -u root -p < sql/schema.sql
CREATE DATABASE IF NOT EXISTS searchbot CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci;
USE searchbot;

CREATE TABLE IF NOT EXISTS pages (
  id             BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  url            VARCHAR(2048) NOT NULL,
  final_url      VARCHAR(2048) NOT NULL,
  http_status    INT NOT NULL,
  title          TEXT,
  description    TEXT,
  extracted_text MEDIUMTEXT,
  content_hash   CHAR(64) NOT NULL,
  first_seen_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  last_seen_at   TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
                 ON UPDATE CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  UNIQUE KEY uq_pages_url (url(512)),
  KEY idx_pages_hash (content_hash),
  FULLTEXT KEY ft_pages_text (title, extracted_text)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS links (
  id          BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  page_id     BIGINT UNSIGNED NOT NULL,
  href        VARCHAR(2048) NOT NULL,
  anchor_text TEXT,
  PRIMARY KEY (id),
  KEY idx_links_page (page_id),
  CONSTRAINT fk_links_page FOREIGN KEY (page_id) REFERENCES pages(id)
    ON DELETE CASCADE
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS fetches (
  id          BIGINT UNSIGNED NOT NULL AUTO_INCREMENT,
  url         VARCHAR(2048) NOT NULL,
  http_status INT NOT NULL DEFAULT 0,
  error       TEXT,
  fetched_at  TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,
  PRIMARY KEY (id),
  KEY idx_fetches_url (url(512)),
  KEY idx_fetches_time (fetched_at)
) ENGINE=InnoDB;

-- Least-privilege application user (set a real password before use):
-- CREATE USER 'searchbot'@'localhost' IDENTIFIED BY 'change-me';
-- GRANT SELECT, INSERT, UPDATE, DELETE ON searchbot.* TO 'searchbot'@'localhost';
