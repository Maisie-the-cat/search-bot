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

-- Helpers: conditional DDL without repeating the information_schema
-- boilerplate per column/index (also keeps this file DRY).
DROP PROCEDURE IF EXISTS sb_add_column;
DROP PROCEDURE IF EXISTS sb_add_index;
DROP PROCEDURE IF EXISTS sb_drop_index;
DELIMITER //
CREATE PROCEDURE sb_add_column(IN tbl VARCHAR(64), IN col VARCHAR(64),
                               IN ddl VARCHAR(512))
BEGIN
  IF (SELECT COUNT(*) FROM information_schema.COLUMNS
      WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = tbl
        AND COLUMN_NAME = col) = 0 THEN
    SET @sb_sql = ddl;
    PREPARE sb_stmt FROM @sb_sql; EXECUTE sb_stmt; DEALLOCATE PREPARE sb_stmt;
  END IF;
END//
CREATE PROCEDURE sb_add_index(IN tbl VARCHAR(64), IN idx VARCHAR(64),
                              IN ddl VARCHAR(512))
BEGIN
  IF (SELECT COUNT(*) FROM information_schema.STATISTICS
      WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = tbl
        AND INDEX_NAME = idx) = 0 THEN
    SET @sb_sql = ddl;
    PREPARE sb_stmt FROM @sb_sql; EXECUTE sb_stmt; DEALLOCATE PREPARE sb_stmt;
  END IF;
END//
CREATE PROCEDURE sb_drop_index(IN tbl VARCHAR(64), IN idx VARCHAR(64))
BEGIN
  IF (SELECT COUNT(*) FROM information_schema.STATISTICS
      WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = tbl
        AND INDEX_NAME = idx) > 0 THEN
    SET @sb_sql = CONCAT('ALTER TABLE ', tbl, ' DROP INDEX ', idx);
    PREPARE sb_stmt FROM @sb_sql; EXECUTE sb_stmt; DEALLOCATE PREPARE sb_stmt;
  END IF;
END//
DELIMITER ;

-- ---- pages: v2 columns ----
CALL sb_add_column('pages', 'url_hash', 'ALTER TABLE pages ADD COLUMN url_hash CHAR(64) NOT NULL DEFAULT '''' AFTER url');
CALL sb_add_column('pages', 'canonical', 'ALTER TABLE pages ADD COLUMN canonical VARCHAR(2048) NOT NULL DEFAULT '''' AFTER final_url');
CALL sb_add_column('pages', 'links_hash', 'ALTER TABLE pages ADD COLUMN links_hash CHAR(64) NOT NULL DEFAULT '''' AFTER content_hash');
CALL sb_add_column('pages', 'language', 'ALTER TABLE pages ADD COLUMN language VARCHAR(16) NOT NULL DEFAULT '''' AFTER links_hash');
CALL sb_add_column('pages', 'simhash', 'ALTER TABLE pages ADD COLUMN simhash BIGINT UNSIGNED NOT NULL DEFAULT 0 AFTER language');
CALL sb_add_column('pages', 'open_graph', 'ALTER TABLE pages ADD COLUMN open_graph TEXT AFTER simhash');
CALL sb_add_column('pages', 'json_ld', 'ALTER TABLE pages ADD COLUMN json_ld MEDIUMTEXT AFTER open_graph');
CALL sb_add_column('pages', 'etag', 'ALTER TABLE pages ADD COLUMN etag VARCHAR(512) NOT NULL DEFAULT '''' AFTER json_ld');
CALL sb_add_column('pages', 'last_modified', 'ALTER TABLE pages ADD COLUMN last_modified VARCHAR(128) NOT NULL DEFAULT '''' AFTER etag');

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

CALL sb_drop_index('pages', 'uq_pages_url');
CALL sb_add_index('pages', 'uq_pages_url_hash', 'ALTER TABLE pages ADD UNIQUE KEY uq_pages_url_hash (url_hash)');
CALL sb_add_index('pages', 'idx_pages_simhash', 'ALTER TABLE pages ADD KEY idx_pages_simhash (simhash)');
CALL sb_add_index('pages', 'idx_pages_language', 'ALTER TABLE pages ADD KEY idx_pages_language (language)');
CALL sb_add_index('pages', 'idx_pages_last_seen', 'ALTER TABLE pages ADD KEY idx_pages_last_seen (last_seen_at)');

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
CALL sb_add_index('pages', 'ft_pages_text', 'ALTER TABLE pages ADD FULLTEXT KEY ft_pages_text (title, description, extracted_text)');

-- ---- links: href_hash (v2) + UNIQUE(page_id, href_hash) (v3) ----
CALL sb_add_column('links', 'href_hash', 'ALTER TABLE links ADD COLUMN href_hash CHAR(64) NOT NULL DEFAULT '''' AFTER href');
UPDATE links SET href_hash = SHA2(href, 256) WHERE LENGTH(href_hash) <> 64;
-- One row per (page, href): drop later duplicates before the unique key.
DELETE l FROM links l
  JOIN links keep
    ON keep.page_id = l.page_id AND keep.href_hash = l.href_hash
   AND keep.id < l.id;
CALL sb_add_index('links', 'idx_links_href_hash', 'ALTER TABLE links ADD KEY idx_links_href_hash (href_hash)');
CALL sb_add_index('links', 'uq_links_page_href', 'ALTER TABLE links ADD UNIQUE KEY uq_links_page_href (page_id, href_hash)');
-- The unique key's page_id prefix replaces the old page index.
CALL sb_drop_index('links', 'idx_links_page');

-- ---- fetches: url_hash (v2) ----
CALL sb_add_column('fetches', 'url_hash', 'ALTER TABLE fetches ADD COLUMN url_hash CHAR(64) NOT NULL DEFAULT '''' AFTER url');
UPDATE fetches SET url_hash = SHA2(url, 256) WHERE LENGTH(url_hash) <> 64;
CALL sb_add_index('fetches', 'idx_fetches_url_hash', 'ALTER TABLE fetches ADD KEY idx_fetches_url_hash (url_hash)');
CALL sb_drop_index('fetches', 'idx_fetches_url');

DROP PROCEDURE IF EXISTS sb_add_column;
DROP PROCEDURE IF EXISTS sb_add_index;
DROP PROCEDURE IF EXISTS sb_drop_index;

-- Record versions last, only once every step above has completed.
INSERT IGNORE INTO schema_migrations (version) VALUES (2), (3);
