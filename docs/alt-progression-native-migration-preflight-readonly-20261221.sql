-- CosmicCuddle — supplementary read-only migration metadata review.
-- Pinned Core 25925f4e6945ff433e2cb6115a5c2a7577dd1e54.
-- Use only on a restored disposable copy, alongside the existing 27-table preflight.
-- No character rows, identity data, changes, commissioning, or activation.
-- Any returned row, SQL error, or insufficient metadata visibility requires review.
-- Expected: empty mismatch grid. Not a replacement for the original preflight.

WITH expected AS (
    SELECT 'character_queststatus' AS table_name, 'status' AS column_name, 'tinyint unsigned' AS column_type, 'NO' AS nullable
    UNION ALL SELECT 'character_queststatus', 'explored', 'tinyint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'timer', 'int unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'mobcount1', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'mobcount2', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'mobcount3', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'mobcount4', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'itemcount1', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'itemcount2', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'itemcount3', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'itemcount4', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'itemcount5', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'itemcount6', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'character_queststatus', 'playercount', 'smallint unsigned', 'NO'
    UNION ALL SELECT 'characters', 'race', 'tinyint unsigned', 'NO'
    UNION ALL SELECT 'characters', 'class', 'tinyint unsigned', 'NO'
    UNION ALL SELECT 'characters', 'level', 'tinyint unsigned', 'NO'
    UNION ALL SELECT 'characters', 'name', 'varchar(12)', 'NO'
    UNION ALL SELECT 'characters', 'taximask', 'text', 'NO'
)
SELECT e.table_name, e.column_name, e.column_type AS expected_type,
       c.COLUMN_TYPE AS actual_type, e.nullable AS expected_nullable,
       c.IS_NULLABLE AS actual_nullable, c.EXTRA, c.GENERATION_EXPRESSION
FROM expected e
LEFT JOIN information_schema.COLUMNS c
  ON c.TABLE_SCHEMA=DATABASE()
 AND BINARY c.TABLE_NAME=BINARY e.table_name
 AND BINARY c.COLUMN_NAME=BINARY e.column_name
WHERE c.COLUMN_NAME IS NULL
   OR BINARY c.COLUMN_TYPE<>BINARY e.column_type
   OR BINARY c.IS_NULLABLE<>BINARY e.nullable
   OR c.EXTRA<>'' OR c.GENERATION_EXPRESSION<>''
ORDER BY e.table_name,e.column_name;

-- Text columns used for reference display and taxi-mask preservation.
-- Exact pinned charset and collation; no normalization or schema repair.
WITH expected AS (
    SELECT 'name' AS column_name, 'utf8mb4_bin' AS expected_collation
    UNION ALL SELECT 'taximask','utf8mb4_unicode_ci'
)
SELECT e.column_name, e.expected_collation,
       c.CHARACTER_SET_NAME, c.COLLATION_NAME
FROM expected e
LEFT JOIN information_schema.COLUMNS c
  ON c.TABLE_SCHEMA=DATABASE()
 AND BINARY c.TABLE_NAME=BINARY 'characters'
 AND BINARY c.COLUMN_NAME=BINARY e.column_name
WHERE c.COLUMN_NAME IS NULL
   OR NOT (c.CHARACTER_SET_NAME <=> 'utf8mb4')
   OR NOT (c.COLLATION_NAME <=> e.expected_collation)
ORDER BY e.column_name;
