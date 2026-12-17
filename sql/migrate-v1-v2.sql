-- Migrate a v1 or v2 search-bot database to schema v3.
-- (The filename is historical: it originally migrated v1 -> v2, and now
-- also applies the v2 -> v3 changes: links UNIQUE(page_id, href_hash)
-- for link diffing, a FULLTEXT index covering description, and a
-- last_seen_at index for validator loading.)
--
-- Idempotent and resumable: every DDL step is conditional on
-- information_schema, backfills/dedups can safely re-run, and the schema
-- version is recorded only at the very end. Running it twice, or again
-- after an interruption, succeeds and keeps existing data. Works on
-- MariaDB and MySQL 8 (no MariaDB-only ADD COLUMN IF NOT EXISTS).
-- Back up first. Run: mysql -u root -p searchbot < sql/migrate-v1-v2.sql
USE searchbot;

CREATE TABLE IF NOT EXISTS schema_migrations (
  version INT NOT NULL PRIMARY KEY,
  applied_at TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP
) ENGINE=InnoDB;

-- ---- pages: v2 columns ----
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'url_hash') = 0,
              'ALTER TABLE pages ADD COLUMN url_hash CHAR(64) NOT NULL DEFAULT '''' AFTER url',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'canonical') = 0,
              'ALTER TABLE pages ADD COLUMN canonical VARCHAR(2048) NOT NULL DEFAULT '''' AFTER final_url',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'links_hash') = 0,
              'ALTER TABLE pages ADD COLUMN links_hash CHAR(64) NOT NULL DEFAULT '''' AFTER content_hash',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'language') = 0,
              'ALTER TABLE pages ADD COLUMN language VARCHAR(16) NOT NULL DEFAULT '''' AFTER links_hash',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'simhash') = 0,
              'ALTER TABLE pages ADD COLUMN simhash BIGINT UNSIGNED NOT NULL DEFAULT 0 AFTER language',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'open_graph') = 0,
              'ALTER TABLE pages ADD COLUMN open_graph TEXT AFTER simhash',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'json_ld') = 0,
              'ALTER TABLE pages ADD COLUMN json_ld MEDIUMTEXT AFTER open_graph',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'etag') = 0,
              'ALTER TABLE pages ADD COLUMN etag VARCHAR(512) NOT NULL DEFAULT '''' AFTER json_ld',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND COLUMN_NAME = 'last_modified') = 0,
              'ALTER TABLE pages ADD COLUMN last_modified VARCHAR(128) NOT NULL DEFAULT '''' AFTER etag',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

UPDATE pages SET url_hash = SHA2(url, 256) WHERE LENGTH(url_hash) <> 64;
-- The v1 unique key on url(512) could merge distinct long URLs; v2+ keys
-- on the full URL hash. Collapse any duplicate url_hash rows (same URL
-- stored twice) onto the oldest row, moving their links with them,
-- before adding the unique key.
UPDATE links l
  JOIN pages p ON l.page_id = p.id
  JOIN (SELECT url_hash, MIN(id) AS keep_id FROM pages GROUP BY url_hash) k
    ON k.url_hash = p.url_hash
  SET l.page_id = k.keep_id
  WHERE p.id <> k.keep_id;
DELETE p FROM pages p
  JOIN (SELECT url_hash, MIN(id) AS keep_id FROM pages GROUP BY url_hash) k
    ON k.url_hash = p.url_hash
  WHERE p.id > k.keep_id;

SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND INDEX_NAME = 'uq_pages_url') > 0,
              'ALTER TABLE pages DROP INDEX uq_pages_url', 'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND INDEX_NAME = 'uq_pages_url_hash') = 0,
              'ALTER TABLE pages ADD UNIQUE KEY uq_pages_url_hash (url_hash)',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND INDEX_NAME = 'idx_pages_simhash') = 0,
              'ALTER TABLE pages ADD KEY idx_pages_simhash (simhash)', 'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND INDEX_NAME = 'idx_pages_language') = 0,
              'ALTER TABLE pages ADD KEY idx_pages_language (language)', 'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND INDEX_NAME = 'idx_pages_last_seen') = 0,
              'ALTER TABLE pages ADD KEY idx_pages_last_seen (last_seen_at)',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

-- FULLTEXT must cover description (v3) for description relevance in
-- search. Drop a pre-v3 ft_pages_text that lacks it, then (re)add.
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND INDEX_NAME = 'ft_pages_text') > 0
              AND (SELECT COUNT(*) FROM information_schema.STATISTICS
                   WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                     AND INDEX_NAME = 'ft_pages_text'
                     AND COLUMN_NAME = 'description') = 0,
              'ALTER TABLE pages DROP INDEX ft_pages_text', 'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'pages'
                 AND INDEX_NAME = 'ft_pages_text') = 0,
              'ALTER TABLE pages ADD FULLTEXT KEY ft_pages_text (title, description, extracted_text)',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

-- ---- links: href_hash (v2) + UNIQUE(page_id, href_hash) (v3) ----
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'links'
                 AND COLUMN_NAME = 'href_hash') = 0,
              'ALTER TABLE links ADD COLUMN href_hash CHAR(64) NOT NULL DEFAULT '''' AFTER href',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
UPDATE links SET href_hash = SHA2(href, 256) WHERE LENGTH(href_hash) <> 64;
-- One row per (page, href): drop later duplicates before the unique key.
DELETE l FROM links l
  JOIN links keep
    ON keep.page_id = l.page_id AND keep.href_hash = l.href_hash
   AND keep.id < l.id;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'links'
                 AND INDEX_NAME = 'idx_links_href_hash') = 0,
              'ALTER TABLE links ADD KEY idx_links_href_hash (href_hash)',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'links'
                 AND INDEX_NAME = 'uq_links_page_href') = 0,
              'ALTER TABLE links ADD UNIQUE KEY uq_links_page_href (page_id, href_hash)',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
-- The unique key's page_id prefix replaces the old page index.
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'links'
                 AND INDEX_NAME = 'idx_links_page') > 0,
              'ALTER TABLE links DROP INDEX idx_links_page', 'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

-- ---- fetches: url_hash (v2) ----
SET @sql = IF((SELECT COUNT(*) FROM information_schema.COLUMNS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'fetches'
                 AND COLUMN_NAME = 'url_hash') = 0,
              'ALTER TABLE fetches ADD COLUMN url_hash CHAR(64) NOT NULL DEFAULT '''' AFTER url',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
UPDATE fetches SET url_hash = SHA2(url, 256) WHERE LENGTH(url_hash) <> 64;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'fetches'
                 AND INDEX_NAME = 'idx_fetches_url_hash') = 0,
              'ALTER TABLE fetches ADD KEY idx_fetches_url_hash (url_hash)',
              'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;
SET @sql = IF((SELECT COUNT(*) FROM information_schema.STATISTICS
               WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'fetches'
                 AND INDEX_NAME = 'idx_fetches_url') > 0,
              'ALTER TABLE fetches DROP INDEX idx_fetches_url', 'SELECT 1');
PREPARE stmt FROM @sql; EXECUTE stmt; DEALLOCATE PREPARE stmt;

-- Record versions last, only once every step above has completed.
INSERT IGNORE INTO schema_migrations (version) VALUES (2), (3);
