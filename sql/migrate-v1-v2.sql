-- Migrate a v1 search-bot database to schema v2.
-- Back up first. Run: mysql -u root -p searchbot < sql/migrate-v1-v2.sql
USE searchbot;

CREATE TABLE IF NOT EXISTS schema_migrations (
  version INT NOT NULL PRIMARY KEY,
  applied_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
) ENGINE=InnoDB;

ALTER TABLE pages
  ADD COLUMN url_hash CHAR(64) NOT NULL DEFAULT '' AFTER url,
  ADD COLUMN canonical VARCHAR(2048) NOT NULL DEFAULT '' AFTER final_url,
  ADD COLUMN links_hash CHAR(64) NOT NULL DEFAULT '' AFTER content_hash,
  ADD COLUMN language VARCHAR(16) NOT NULL DEFAULT '' AFTER links_hash,
  ADD COLUMN simhash BIGINT UNSIGNED NOT NULL DEFAULT 0 AFTER language,
  ADD COLUMN open_graph TEXT AFTER simhash,
  ADD COLUMN json_ld MEDIUMTEXT AFTER open_graph,
  ADD COLUMN etag VARCHAR(512) NOT NULL DEFAULT '' AFTER json_ld,
  ADD COLUMN last_modified VARCHAR(128) NOT NULL DEFAULT '' AFTER etag;
UPDATE pages SET url_hash = SHA2(url, 256) WHERE LENGTH(url_hash) = 0;
-- The v1 unique key on url(512) could merge distinct long URLs; v2 keys on
-- the full URL hash. If duplicate url_hash rows exist (same URL stored
-- twice), resolve them before adding the unique key.
ALTER TABLE pages DROP INDEX uq_pages_url, ADD UNIQUE KEY uq_pages_url_hash (url_hash),
  ADD KEY idx_pages_simhash (simhash), ADD KEY idx_pages_language (language);

ALTER TABLE links
  ADD COLUMN href_hash CHAR(64) NOT NULL DEFAULT '' AFTER href,
  ADD KEY idx_links_href_hash (href_hash);
UPDATE links SET href_hash = SHA2(href, 256) WHERE LENGTH(href_hash) = 0;

ALTER TABLE fetches
  ADD COLUMN url_hash CHAR(64) NOT NULL DEFAULT '' AFTER url,
  ADD KEY idx_fetches_url_hash (url_hash);
UPDATE fetches SET url_hash = SHA2(url, 256) WHERE LENGTH(url_hash) = 0;
ALTER TABLE fetches DROP INDEX idx_fetches_url;

INSERT IGNORE INTO schema_migrations (version) VALUES (2);
