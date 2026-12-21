"""Two observed MySQL auth DDL spelling differences, not generic normalization.

Use only for the isolated auth restore comparator. Exact data and every
other DDL byte must match. Require independently queried effective metadata.
"""
RULES = {
    b"account": (
        b"  \x60locale\x60 varchar(4) COLLATE utf8mb4_unicode_ci NOT NULL DEFAULT 'enUS',\n",
        b"  \x60locale\x60 varchar(4) CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci NOT NULL DEFAULT 'enUS',\n"),
    b"uptime": (
        b"  \x60ShutdownReason\x60 varchar(255) COLLATE utf8mb4_unicode_ci NOT NULL DEFAULT '',\n",
        b"  \x60ShutdownReason\x60 varchar(255) CHARACTER SET utf8mb4 COLLATE utf8mb4_unicode_ci NOT NULL DEFAULT '',\n"),
}

TARGETS = """ FROM information_schema.COLUMNS c
JOIN information_schema.TABLES t ON t.TABLE_SCHEMA=c.TABLE_SCHEMA AND t.TABLE_NAME=c.TABLE_NAME
WHERE c.TABLE_SCHEMA=DATABASE() AND
((BINARY c.TABLE_NAME='account' AND BINARY c.COLUMN_NAME='locale')
 OR (BINARY c.TABLE_NAME='uptime' AND BINARY c.COLUMN_NAME='ShutdownReason'))"""

def verified_metadata(query, source, clone):
    """Read live effective metadata from both isolated databases."""
    shape = ("SELECT COUNT(*)"+TARGETS+
        " AND t.TABLE_TYPE='BASE TABLE' AND t.ENGINE='InnoDB'"
        " AND t.TABLE_COLLATION='utf8mb4_unicode_ci'"
        " AND c.CHARACTER_SET_NAME='utf8mb4' AND c.COLLATION_NAME='utf8mb4_unicode_ci'"
        " AND c.IS_NULLABLE='NO' AND c.EXTRA='' AND c.GENERATION_EXPRESSION=''"
        " AND ((BINARY c.TABLE_NAME='account' AND c.COLUMN_TYPE='varchar(4)' AND BINARY c.COLUMN_DEFAULT='enUS')"
        " OR (BINARY c.TABLE_NAME='uptime' AND c.COLUMN_TYPE='varchar(255)' AND BINARY c.COLUMN_DEFAULT=''))")
    metadata = ("SELECT c.TABLE_NAME,c.COLUMN_NAME,c.ORDINAL_POSITION,c.COLUMN_TYPE,"
        "c.IS_NULLABLE,HEX(c.COLUMN_DEFAULT),c.CHARACTER_SET_NAME,c.COLLATION_NAME,"
        "c.EXTRA,HEX(c.GENERATION_EXPRESSION),HEX(c.COLUMN_COMMENT),t.TABLE_COLLATION"+
        TARGETS+" ORDER BY BINARY c.TABLE_NAME,BINARY c.COLUMN_NAME")
    if any(query(shape, name).strip() != "2" for name in (source, clone)):
        return False
    a, b = (query(metadata, name).strip() for name in (source, clone))
    return len(a.splitlines()) == 2 and a == b

def canonical_lines(lines):
    """Only rewrite two exact lines in their exact CREATE TABLE context."""
    table = None
    counts = {name: 0 for name in RULES}
    for line in lines:
        if line.startswith(b"CREATE TABLE \x60") and line.endswith(b"\x60 (\n"):
            table = line[len(b"CREATE TABLE \x60"):-len(b"\x60 (\n")]
        elif line.startswith(b") ENGINE="):
            table = None
        if table in RULES and line in RULES[table]:
            counts[table] += 1
            yield RULES[table][1]
        else:
            yield line
    if any(count != 1 for count in counts.values()):
        raise ValueError("auth DDL target lines missing, changed or repeated")
