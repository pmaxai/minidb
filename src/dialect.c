/* Statements written for another database (PostgreSQL, MySQL, SQL Server,
 * pgvector, sqlite-vec, the shells sqlite3 and psql): after one failed, the
 * hint says how the same is said here. */
#include <string.h>
#include <strings.h>

#include "error.h"
#include "lexer.h"

/* Functions minidb does not have: names between bars. */
static const struct {
    const char *names, *hint;
} functions[] = {
    {"|now|getdate|sysdate|sysdatetime|curdate|curtime|getutcdate|utc_timestamp|localtime|localtimestamp|clock_timestamp|today|",
     "datetime('now') is the time as 'YYYY-MM-DD HH:MM:SS' (UTC), date('now') the day, unixepoch() its seconds; as a DEFAULT: CURRENT_TIMESTAMP"},
    {"|date_trunc|datetrunc|", "date(d, 'start of month') and date(d, 'start of year') cut a day, strftime('%Y-%m-%d %H:00:00', d) a time"},
    {"|year|month|day|hour|minute|second|week|quarter|dayofweek|dayofmonth|dayofyear|weekday|weekofyear|date_part|datepart|dayname|monthname|",
     "strftime('%Y', d) gives a part of a time, as text: %m month, %d day, %H hour, %M minute, %S second, %w weekday (0 = Sunday), %j day of the year, %W week"},
    {"|date_format|to_char|time_format|format_date|format_datetime|", "strftime('%Y-%m-%d %H:%M', d) writes a time, printf('%.2f', x) a number"},
    {"|dateadd|date_add|adddate|date_sub|subdate|add_months|timestampadd|date_plus|", "date(d, '+1 day'), date(d, '-1 month'), datetime(d, '+2 hours') move a time"},
    {"|datediff|date_diff|timestampdiff|age|months_between|", "julianday(a) - julianday(b) is the difference in days, unixepoch(a) - unixepoch(b) in seconds, timediff(a, b) as text"},
    {"|to_timestamp|from_unixtime|unix_timestamp|str_to_date|to_date|parse_date|make_date|datefromparts|to_datetime|",
     "times are texts such as '2026-12-24 09:30:00'; datetime(n, 'unixepoch') makes one of seconds, unixepoch(d) gives the seconds"},
    {"|nvl|nvl2|zeroifnull|", "coalesce(x, y, …) or ifnull(x, y) takes the first that is not NULL"},
    {"|decode|choose|", "CASE x WHEN a THEN b ELSE c END, or iif(condition, then, else)"},
    {"|iff|", "iif(condition, then, else)"},
    {"|len|char_length|character_length|datalength|strlen|bit_length|", "length(x) counts characters, octet_length(x) bytes"},
    {"|left|right|mid|substring_index|", "substr(x, 1, n) is the start of a text, substr(x, -n) its end, substr(x, from, n) a part"},
    {"|lpad|rpad|", "printf('%05d', n) fills a number with zeros, printf('%10s', x) and printf('%-10s', x) a text with spaces"},
    {"|repeat|replicate|space|", "printf('%.*c', n, 'x') repeats a character, replace(hex(zeroblob(n)), '00', x) a text"},
    {"|lcase|ucase|initcap|", "lower(x) and upper(x) change the letters' case"},
    {"|split_part|string_to_array|string_split|split|regexp_split_to_table|unnest|explode|flatten|strtok|",
     "json_each('[\"a\",\"b\"]') gives the elements of a JSON list as rows; for 'a,b' in x: json_each('[\"' || replace(x, ',', '\",\"') || '\"]')"},
    {"|regexp|regexp_replace|regexp_match|regexp_matches|regexp_like|regexp_substr|regexp_instr|regexp_extract|rlike|regex|",
     "there are no regular expressions: LIKE 'a%', GLOB '[0-9]*', instr(), replace() and substr() do the most common"},
    {"|gen_random_uuid|uuid|uuid_generate_v4|newid|newsequentialid|random_uuid|",
     "lower(hex(randomblob(16))) makes a random id of 32 digits; an INTEGER PRIMARY KEY numbers the rows by itself"},
    {"|rand|rnd|random_int|randint|", "random() is any whole number of 64 bits: abs(random() % 10) is one from 0 to 9"},
    {"|greatest|least|", "max(a, b, …) and min(a, b, …) with two or more arguments"},
    {"|charindex|strpos|locate|position|", "instr(x, 'a'), the text first, gives the place of 'a' from 1 on, or 0"},
    {"|convert|try_convert|try_cast|safe_cast|to_number|to_text|to_varchar|str|", "CAST(x AS INTEGER), CAST(x AS REAL), CAST(x AS TEXT)"},
    {"|stddev|stddev_samp|stddev_pop|stdev|stdevp|std|variance|var|varp|var_samp|var_pop|",
     "avg(x * x) - avg(x) * avg(x) is the variance, its sqrt() the standard deviation (of all rows; times count(x) / (count(x) - 1.0) for a sample)"},
    {"|bool_and|bool_or|every|logical_and|logical_or|", "min(condition) is 1 if it holds for all rows, max(condition) if it does for one"},
    {"|array_agg|json_agg|jsonb_agg|json_arrayagg|listagg|collect_list|collect_set|", "json_group_array(x) makes a JSON list of a group, group_concat(x, ', ') a text"},
    {"|json_object_agg|jsonb_object_agg|json_objectagg|json_build_object|jsonb_build_object|json_build_array|jsonb_build_array|row_to_json|to_json|to_jsonb|",
     "json_object('name', x, …) and json_array(x, …) make JSON of values, json_group_object(name, x) of the rows of a group"},
    {"|json_array_elements|jsonb_array_elements|json_array_elements_text|jsonb_array_elements_text|json_value|json_query|json_extract_path|json_extract_path_text|openjson|"
     "json_unquote|json_contains|jsonb_contains|json_search|json_keys|jsonb_object_keys|json_object_keys|json_length|json_table|get_json_object|jsonb_path_query|jsonb_array_length|json_scalar|",
     "x ->> '$.a' takes a value out of JSON, FROM json_each(x, '$.list') gives its elements as rows, json_array_length(x) counts them; "
     "is 'a' in a list: EXISTS (SELECT 1 FROM json_each(x) WHERE value = 'a')"},
    {"|array_length|cardinality|array_contains|array_position|array_append|array_to_string|any_value|", "lists are JSON texts: json_array_length(x), json_each(x), json_insert(x, '$[#]', y)"},
    {"|cosine_distance|cosine_similarity|l2_distance|l1_distance|inner_product|dot_product|euclidean_distance|distance|vector_distance|vec_distance|vector_distance_cos|"
     "vector_cosine_distance|vector_l2_distance|vec_distance_euclidean|array_cosine_similarity|array_distance|list_cosine_similarity|similarity|vector_search|vector_top_k|",
     "vec_distance_cosine(a, b) and vec_distance_l2(a, b) are the distances (1 - the first is the cosine similarity): ORDER BY vec_distance_cosine(emb, '[…]') LIMIT 10"},
    {"|to_vector|vec_f32|vector32|vector_from_text|vec_from_text|vec_fromtext|vec_normalize|l2_normalize|",
     "a vector is written as a text, '[0.1, 0.2, 0.3]', with as many numbers as the column's VECTOR(n) says"},
    {"|embedding|embeddings|get_embedding|create_embedding|generate_embedding|generate_embeddings|embed_text|text_embedding|ai_embed|vectorize|",
     "embed(text) makes a vector of a text with a built-in model, embed(text, 'model') with another one: SELECT * FROM minidb_models"},
    {"|to_tsvector|to_tsquery|plainto_tsquery|websearch_to_tsquery|phraseto_tsquery|ts_rank|ts_rank_cd|ts_headline|contains|freetext|match_bm25|",
     "keyword search: CREATE VIRTUAL TABLE t_fts USING fts5(body), then SELECT … FROM t_fts WHERE t_fts MATCH 'word' ORDER BY rank; snippet() shows the place"},
    {"|version|", "sqlite_version() gives the version of SQLite that minidb follows"},
    {"|database|current_database|db_name|current_schema|schema_name|", "the database is the file that minidb was started with: PRAGMA database_list"},
    {"|user|current_user|session_user|system_user|suser_name|", "there are no users in a database"},
    {"|last_insert_id|scope_identity|lastval|currval|nextval|setval|identity|", "last_insert_rowid() gives the last new row's id; or INSERT … RETURNING id"},
    {"|row_count|rowcount|found_rows|rows_affected|", "changes() counts the rows of the last statement that changed any"},
    {"|isnumeric|isdate|is_number|try_parse|", "typeof(x) says what a value is; typeof(x + 0), x GLOB '[0-9]*' and date(x) IS NOT NULL test texts"},
    {"|ascii|ord|chr|nchar|", "unicode(x) gives the number of a character, char(n) the character"},
    {"|md5|sha1|sha2|sha256|crc32|hash|checksum|hashbytes|", "there are no hash functions; hex(x) shows the bytes of a value"},
    {"|translate|overlay|stuff|", "replace(x, 'a', 'b'), one in the other for several characters"},
    {"|truncate|square|cbrt|", "trunc(x), round(x, digits) and pow(x, y)"},
    {"|quotename|quote_ident|quote_literal|format_type|", "quote(x) writes a value as SQL, printf('\"%w\"', x) a name"},
    {"|sleep|pg_sleep|waitfor|benchmark|", "a statement cannot wait; do that in the program"},
    {"|coalesce_blank|ifblank|", "coalesce(nullif(x, ''), y)"},
    {"|any|some|all|", "x IN (1, 2, 3) or x IN (SELECT …); for a list in JSON: x IN (SELECT value FROM json_each('[1, 2, 3]'))"},
};

/* Words at which a statement failed. first: its first word, call: the
 * function in whose brackets the place is, before and after: the words
 * around it; NULL: any. */
static const struct {
    const char *first, *call, *before, *at, *after, *hint;
} words[] = {
    /* the first word */
    {NULL, NULL, "", "SHOW", NULL, "SELECT name FROM sqlite_schema WHERE type = 'table' lists the tables, PRAGMA table_info(t) the columns of t"},
    {NULL, NULL, "", "DESCRIBE", NULL, "PRAGMA table_info(t) lists the columns of t, SELECT sql FROM sqlite_schema WHERE name = 't' shows its CREATE TABLE"},
    {NULL, NULL, "", "DESC", NULL, "PRAGMA table_info(t) lists the columns of t, SELECT sql FROM sqlite_schema WHERE name = 't' shows its CREATE TABLE"},
    {NULL, NULL, "", ".", NULL, "expected SQL: SELECT name FROM sqlite_schema WHERE type = 'table' does what .tables does, SELECT sql FROM sqlite_schema what .schema does"},
    {NULL, NULL, "", "\\", NULL, "expected SQL: SELECT name FROM sqlite_schema WHERE type = 'table' does what \\dt does, PRAGMA table_info(t) what \\d t does"},
    {NULL, NULL, "", "TRUNCATE", NULL, "DELETE FROM t deletes every row of t"},
    {NULL, NULL, "", "START", NULL, "BEGIN starts a transaction, COMMIT or ROLLBACK ends it"},
    {NULL, NULL, "", "SET", NULL, "settings are PRAGMAs: PRAGMA name = value; there are no variables (use parameters, ?1 or :name, or WITH)"},
    {NULL, NULL, "", "DECLARE", NULL, "there are no variables: use parameters, ?1 or :name, or WITH x AS (SELECT …)"},
    {NULL, NULL, "", "GRANT", NULL, "there are no users in a database; ./minidb serve asks for a token"},
    {NULL, NULL, "", "REVOKE", NULL, "there are no users in a database; ./minidb serve asks for a token"},
    {NULL, NULL, "", "CALL", NULL, "there are no stored procedures: send their statements; CREATE TRIGGER runs statements after a change"},
    {NULL, NULL, "", "EXEC", NULL, "there are no stored procedures: send their statements; CREATE TRIGGER runs statements after a change"},
    {NULL, NULL, "", "EXECUTE", NULL, "there are no stored procedures: send their statements; CREATE TRIGGER runs statements after a change"},
    {NULL, NULL, "", "DO", NULL, "there are no blocks of code: send the statements one after the other"},
    {NULL, NULL, "", "IF", NULL, "there is no IF statement: CREATE TABLE IF NOT EXISTS, INSERT … WHERE NOT EXISTS (…) and CASE WHEN … END do most of it"},
    {NULL, NULL, "", "MERGE", NULL, "INSERT INTO t (…) SELECT … FROM s WHERE true ON CONFLICT (id) DO UPDATE SET x = excluded.x inserts or updates"},
    {NULL, NULL, "", "COPY", NULL, "INSERT INTO t VALUES (…), (…) takes many rows at once; read_vectors('file', n) reads vectors from a file"},
    {NULL, NULL, "", "LOAD", NULL, "INSERT INTO t VALUES (…), (…) takes many rows at once; read_vectors('file', n) reads vectors from a file"},
    {NULL, NULL, "", "COMMENT", NULL, "write comments into the CREATE statement (-- text): sqlite_schema keeps it as it is written"},
    {NULL, NULL, "", "LOCK", NULL, "BEGIN IMMEDIATE lets nobody else write until COMMIT"},
    {NULL, NULL, "", "ATTACH", NULL, "a process has one database; CREATE BRANCH makes a copy to try changes in"},
    {NULL, NULL, "", "OPTIMIZE", NULL, "nothing to do: indexes are kept in order by themselves"},
    {"USE", NULL, "USE", NULL, NULL, "a process has one database, the file it was started with; USE BRANCH name goes to a branch of it"},
    {"BEGIN", NULL, NULL, "ISOLATION", NULL, "BEGIN alone: a transaction always sees the database as it was when it started"},
    {"BEGIN", NULL, NULL, "READ", NULL, "BEGIN alone: a transaction always sees the database as it was when it started"},
    {"BEGIN", NULL, "BEGIN", "WORK", NULL, "BEGIN alone, or BEGIN IMMEDIATE to write at once"},
    /* CREATE … */
    {"CREATE", NULL, "CREATE", "OR", "REPLACE", "there is no CREATE OR REPLACE: DROP VIEW IF EXISTS v; CREATE VIEW v AS … (or DROP TABLE, DROP TRIGGER)"},
    {"CREATE", NULL, "CREATE", "SEQUENCE", NULL, "an INTEGER PRIMARY KEY numbers new rows by itself (with AUTOINCREMENT no number is used again)"},
    {"CREATE", NULL, "CREATE", "DATABASE", NULL, "a database is a file: ./minidb PATH makes it; CREATE BRANCH makes a copy inside it"},
    {"CREATE", NULL, "CREATE", "SCHEMA", NULL, "there are no schemas: CREATE TABLE sales_orders (…) instead of sales.orders"},
    {"CREATE", NULL, "CREATE", "EXTENSION", NULL, "nothing to install: VECTOR(n) columns, vec_distance_cosine(), CREATE VECTOR INDEX, embed() and fts5 tables are built in"},
    {"CREATE", NULL, "CREATE", "FUNCTION", NULL, "there are no functions of one's own: a view keeps an expression, CREATE TRIGGER runs statements after a change"},
    {"CREATE", NULL, "CREATE", "PROCEDURE", NULL, "there are no stored procedures: a view keeps a query, CREATE TRIGGER runs statements after a change"},
    {"CREATE", NULL, "CREATE", "TYPE", NULL, "there are no types of one's own: TEXT CHECK (c IN ('new', 'done')) is an enum"},
    {"CREATE", NULL, "CREATE", "MATERIALIZED", NULL, "CREATE TABLE name AS SELECT … keeps a query's rows; triggers can keep it up to date"},
    {"CREATE", NULL, "CREATE", "FULLTEXT", NULL, "keyword search: CREATE VIRTUAL TABLE t_fts USING fts5(body, content = 't', content_rowid = 'id')"},
    {"CREATE", NULL, "CREATE", "USER", NULL, "there are no users in a database; ./minidb serve asks for a token"},
    {"CREATE", NULL, "CREATE", "ROLE", NULL, "there are no users in a database; ./minidb serve asks for a token"},
    {"CREATE", NULL, "CONCURRENTLY", NULL, NULL, "leave CONCURRENTLY out: CREATE INDEX name ON t (column)"},
    {"CREATE", NULL, NULL, "USING", "BTREE", "CREATE INDEX name ON t (column): every index is a B-tree"},
    {"CREATE", NULL, NULL, "USING", "HASH", "CREATE INDEX name ON t (column) serves = as well"},
    {"CREATE", NULL, NULL, "USING", "GIN", "keyword search: CREATE VIRTUAL TABLE t_fts USING fts5(body); a value in JSON: CREATE INDEX name ON t (doc ->> '$.key')"},
    {"CREATE", NULL, NULL, "USING", "HNSW", "CREATE VECTOR INDEX name ON t (emb) METRIC cosine (or l2)"},
    {"CREATE", NULL, NULL, "USING", "IVFFLAT", "CREATE VECTOR INDEX name ON t (emb) METRIC cosine (or l2)"},
    {"CREATE", NULL, "USING", "VEC0", NULL, "vectors need no virtual table: CREATE TABLE t (id INTEGER PRIMARY KEY, emb VECTOR(384)), then CREATE VECTOR INDEX i ON t (emb) METRIC cosine"},
    {"CREATE", NULL, "USING", "FTS3", NULL, "expected fts5, which has all of it: CREATE VIRTUAL TABLE t_fts USING fts5(body)"},
    {"CREATE", NULL, "USING", "FTS4", NULL, "expected fts5, which has all of it: CREATE VIRTUAL TABLE t_fts USING fts5(body)"},
    {"CREATE", NULL, ",", "INDEX", NULL, "indexes come after the table: CREATE INDEX name ON t (column)"},
    {"CREATE", NULL, ",", "FULLTEXT", NULL, "keyword search has a table of its own: CREATE VIRTUAL TABLE t_fts USING fts5(body, content = 't', content_rowid = 'id')"},
    {"CREATE", NULL, NULL, "AUTO_INCREMENT", NULL, "id INTEGER PRIMARY KEY numbers new rows by itself (INTEGER PRIMARY KEY AUTOINCREMENT: no number is used again)"},
    {"CREATE", NULL, NULL, "IDENTITY", NULL, "id INTEGER PRIMARY KEY numbers new rows by itself (INTEGER PRIMARY KEY AUTOINCREMENT: no number is used again)"},
    {"CREATE", NULL, "COMMENT", NULL, NULL, "write comments as -- text: sqlite_schema keeps the statement as it is written"},
    {"CREATE", NULL, ")", "ENGINE", NULL, "leave ENGINE, CHARSET, COLLATE and the like after the ')' out"},
    {"CREATE", NULL, ")", "DEFAULT", NULL, "leave ENGINE, CHARSET, COLLATE and the like after the ')' out"},
    {"CREATE", NULL, ")", "CHARSET", NULL, "leave ENGINE, CHARSET, COLLATE and the like after the ')' out"},
    {"CREATE", NULL, ")", "PARTITION", NULL, "leave PARTITION BY out: a table has one part"},
    {"CREATE", NULL, ")", "TABLESPACE", NULL, "leave TABLESPACE out"},
    {"CREATE", NULL, NULL, "INCLUDE", NULL, "add the columns to the index itself: CREATE INDEX name ON t (a, b); a query that needs no other column reads only the index"},
    /* changes */
    {"INSERT", NULL, NULL, "DUPLICATE", NULL, "ON CONFLICT (id) DO UPDATE SET name = excluded.name (id: the key that is there already)"},
    {"INSERT", NULL, "INSERT", "IGNORE", NULL, "INSERT OR IGNORE INTO t …, or INSERT INTO t … ON CONFLICT DO NOTHING"},
    {"INSERT", NULL, "INSERT", "OVERWRITE", NULL, "DELETE FROM t first; INSERT OR REPLACE INTO t replaces the rows with the same key"},
    {"INSERT", NULL, NULL, "OUTPUT", NULL, "INSERT INTO t (…) VALUES (…) RETURNING id gives columns of the new rows"},
    {"DELETE", NULL, NULL, "USING", NULL, "DELETE FROM t WHERE id IN (SELECT … FROM other WHERE …)"},
    {"DELETE", NULL, NULL, "JOIN", NULL, "DELETE FROM t WHERE id IN (SELECT … FROM other WHERE …)"},
    {"DELETE", NULL, NULL, "LIMIT", NULL, "DELETE FROM t WHERE rowid IN (SELECT rowid FROM t WHERE … ORDER BY … LIMIT n)"},
    {"DELETE", NULL, NULL, "ORDER", NULL, "DELETE FROM t WHERE rowid IN (SELECT rowid FROM t WHERE … ORDER BY … LIMIT n)"},
    {"DELETE", NULL, "DELETE", NULL, "FROM", "DELETE FROM t WHERE id IN (SELECT … FROM other WHERE …)"},
    {"UPDATE", NULL, NULL, "JOIN", NULL, "UPDATE t SET x = o.x FROM other AS o WHERE o.id = t.id"},
    {"UPDATE", NULL, NULL, "LIMIT", NULL, "UPDATE t SET … WHERE rowid IN (SELECT rowid FROM t WHERE … ORDER BY … LIMIT n)"},
    {"ALTER", NULL, NULL, ",", NULL, "one change in each ALTER TABLE statement"},
    {"ALTER", NULL, NULL, "MODIFY", NULL, "a column keeps its type: CREATE TABLE new (…), INSERT INTO new SELECT … FROM t, DROP TABLE t, ALTER TABLE new RENAME TO t"},
    {"ALTER", NULL, NULL, "CHANGE", NULL, "ALTER TABLE t RENAME COLUMN a TO b changes a name; for the type: CREATE TABLE new (…), INSERT INTO new SELECT … FROM t, DROP TABLE t, "
                                           "ALTER TABLE new RENAME TO t"},
    {"ALTER", NULL, NULL, "ENABLE", NULL, "there is no row level security in a database"},
    /* queries */
    {NULL, NULL, "TOP", NULL, NULL, "LIMIT n at the end of the query takes the first n rows"},
    {NULL, NULL, "FETCH", NULL, NULL, "LIMIT n at the end of the query takes the first n rows"},
    {NULL, NULL, "FOR", "UPDATE", NULL, "leave FOR UPDATE out: BEGIN IMMEDIATE lets nobody else write until COMMIT"},
    {NULL, NULL, "FOR", "SHARE", NULL, "leave FOR SHARE out: a transaction always sees the database as it was when it started"},
    {NULL, NULL, NULL, "OFFSET", NULL, "OFFSET comes after LIMIT: LIMIT 10 OFFSET 20, or LIMIT -1 OFFSET 20 for all the rest"},
    {NULL, NULL, "DISTINCT", "ON", NULL, "the first row of each group: SELECT … FROM (SELECT *, row_number() OVER (PARTITION BY a ORDER BY b) AS r FROM t) WHERE r = 1"},
    {NULL, NULL, NULL, "QUALIFY", NULL, "SELECT … FROM (SELECT *, row_number() OVER (…) AS r FROM t) WHERE r = 1"},
    {NULL, NULL, NULL, "PIVOT", NULL, "sum(CASE WHEN month = 1 THEN x END) AS jan, one for each column, with GROUP BY"},
    {NULL, NULL, NULL, "LATERAL", NULL, "a subquery in the SELECT list, or a table function such as json_each(t.x), may read the tables before it"},
    {NULL, NULL, NULL, "APPLY", NULL, "a subquery in the SELECT list, or a table function such as json_each(t.x), may read the tables before it"},
    {NULL, NULL, NULL, "ILIKE", NULL, "LIKE ignores the case of ASCII letters already"},
    {NULL, NULL, NULL, "RLIKE", NULL, "there are no regular expressions: LIKE 'a%', GLOB '[0-9]*'"},
    {NULL, NULL, NULL, "SIMILAR", NULL, "there are no regular expressions: LIKE 'a%', GLOB '[0-9]*'"},
    {NULL, NULL, NULL, "AGAINST", NULL, "keyword search: CREATE VIRTUAL TABLE t_fts USING fts5(body), then … WHERE t_fts MATCH 'word' ORDER BY rank"},
    {NULL, NULL, NULL, "WITHIN", NULL, "percentile_cont(x, 0.5) and percentile_disc(x, 0.5) have both in their brackets; group_concat(x, ',' ORDER BY y)"},
    {NULL, NULL, NULL, "ISNULL", "(", "ifnull(x, y) or coalesce(x, y, …); x IS NULL tests it"},
    {NULL, NULL, "<", "->", NULL, "vec_distance_l2(emb, '[…]') instead of emb <-> '[…]'"},
    {NULL, NULL, "<=", ">", NULL, "vec_distance_cosine(emb, '[…]') instead of emb <=> '[…]' (in MySQL's sense: a IS b)"},
    {NULL, NULL, "<", "#", NULL, "vec_distance_cosine(emb, '[…]') and vec_distance_l2(emb, '[…]') are the distances there are"},
    {NULL, NULL, NULL, "@", ">", "a list in JSON holds 'a': EXISTS (SELECT 1 FROM json_each(x) WHERE value = 'a')"},
    {NULL, NULL, NULL, "@", "@", "there are no variables: PRAGMA name for settings, changes() and last_insert_rowid() for the last statement"},
    {NULL, NULL, NULL, "~", NULL, "there are no regular expressions: LIKE 'a%', GLOB '[0-9]*'"},
    {NULL, NULL, "AT", "TIME", NULL, "datetime(d, 'localtime') and datetime(d, 'utc'), or a shift such as datetime(d, '+2 hours')"},
    {NULL, NULL, "DATE", "'", NULL, "a time is a text without a word before it: '2024-01-01', '2024-01-01 09:30:00'"},
    {NULL, NULL, "TIMESTAMP", "'", NULL, "a time is a text without a word before it: '2024-01-01', '2024-01-01 09:30:00'"},
    {NULL, NULL, "BY", "ALL", NULL, "name the columns: GROUP BY a, b (or 1, 2 for the first and second of the result)"},
    {NULL, NULL, "*", "EXCLUDE", NULL, "name the columns wanted; PRAGMA table_info(t) lists them"},
    {NULL, NULL, "EXCEPT", "(", NULL, "name the columns wanted; PRAGMA table_info(t) lists them (between two queries: EXCEPT SELECT …)"},
    {NULL, NULL, "MINUS", NULL, NULL, "EXCEPT instead of MINUS"},
    {NULL, NULL, "WITH", "(", "NOLOCK", "leave WITH (NOLOCK) out: readers never wait for writers"},
    {NULL, NULL, NULL, "SEPARATOR", NULL, "group_concat(x, ', '), group_concat(x, ', ' ORDER BY y)"},
    {"EXPLAIN", NULL, "ANALYZE", NULL, NULL, "EXPLAIN QUERY PLAN SELECT … shows how a query is run; it does not measure"},
    {"COMMIT", NULL, NULL, "WORK", NULL, "COMMIT alone"},
    {"ROLLBACK", NULL, NULL, "WORK", NULL, "ROLLBACK alone, or ROLLBACK TO name of a savepoint"},
    {"CREATE", NULL, NULL, "ON", "UPDATE", "CREATE TRIGGER touch AFTER UPDATE ON t BEGIN UPDATE t SET changed = CURRENT_TIMESTAMP WHERE id = new.id; END keeps the time of the last change"},
    {"INSERT", NULL, NULL, "SET", NULL, "INSERT INTO t (name, n) VALUES ('x', 1)"},
    {"UPDATE", NULL, NULL, "INNER", NULL, "UPDATE t SET x = o.x FROM other AS o WHERE o.id = t.id"},
    {"UPDATE", NULL, NULL, "LEFT", NULL, "UPDATE t SET x = (SELECT o.x FROM other AS o WHERE o.id = t.id)"},
    {NULL, NULL, ",", ")", NULL, "leave the comma before ')' out"},
    {NULL, NULL, ",", "FROM", NULL, "leave the comma before FROM out"},
    {NULL, NULL, NULL, "INTERVAL", NULL, "date(d, '+1 day') and datetime(d, '-2 hours') move a time"},
    {NULL, NULL, "INTERVAL", NULL, NULL, "date(d, '+1 day') and datetime(d, '-2 hours') move a time"},
    {NULL, NULL, "ARRAY", NULL, NULL, "a vector is a text, '[1, 2, 3]'; json_array(1, 2, 3) makes a list"},
    {NULL, NULL, NULL, "AT", "TIME", "datetime(d, 'localtime') and datetime(d, 'utc'), or a shift such as datetime(d, '+2 hours')"},
    {NULL, "extract", NULL, "FROM", NULL, "strftime('%Y', d) gives a part of a time, as text: %m month, %d day, %H hour, %w weekday; CAST(… AS INTEGER) makes it a number"},
    {NULL, "substring", NULL, "FROM", NULL, "substr(x, from, count): from 1 on"},
    {NULL, "trim", "BOTH", NULL, NULL, "trim(x, 'abc') takes these characters off both ends, ltrim and rtrim off one"},
    {NULL, "trim", "LEADING", NULL, NULL, "ltrim(x, 'abc') takes these characters off the start"},
    {NULL, "trim", "TRAILING", NULL, NULL, "rtrim(x, 'abc') takes these characters off the end"},
    {NULL, "trim", NULL, "FROM", NULL, "trim(x, 'abc') takes these characters off both ends, ltrim and rtrim off one"},
    {NULL, "position", NULL, NULL, NULL, "instr(x, 'a'), the text first, gives the place of 'a' from 1 on, or 0"},
    {NULL, "convert", NULL, NULL, NULL, "CAST(x AS INTEGER), CAST(x AS REAL), CAST(x AS TEXT)"},
};

/* Tables and columns that only others have. */
static const struct {
    const char *part, *hint;
} names[] = {
    {"information_schema.", "SELECT name, sql FROM sqlite_schema WHERE type = 'table' lists the tables, SELECT * FROM pragma_table_info('t') the columns of t"},
    {"pg_", "SELECT name, sql FROM sqlite_schema WHERE type = 'table' lists the tables, SELECT * FROM pragma_table_info('t') the columns of t"},
    {"INFORMATION_SCHEMA.", "SELECT name, sql FROM sqlite_schema WHERE type = 'table' lists the tables, SELECT * FROM pragma_table_info('t') the columns of t"},
    {"sys.", "SELECT name, sql FROM sqlite_schema WHERE type = 'table' lists the tables, SELECT * FROM pragma_table_info('t') the columns of t"},
    {"dual", "SELECT needs no FROM: SELECT 1 + 1"},
};
static const struct {
    const char *name, *hint;
} columns[] = {
    {"INTERVAL", "date(d, '+1 day') and datetime(d, '-2 hours') move a time"},
    {"ARRAY", "a vector is a text, '[1, 2, 3]'; json_array(1, 2, 3) makes a list"},
    {"rownum", "LIMIT n takes the first n rows, row_number() OVER (ORDER BY …) numbers them"},
    {"current_user", "there are no users in a database"},
    {"sysdate", "datetime('now') is the time, date('now') the day"},
    {"systimestamp", "datetime('now') is the time, date('now') the day"},
};

static bool same(const char *w, const Token *t) {
    const size_t n = strlen(w);
    if (w[0] == '\'') return t->kind == TK_STRING; /* (any text) */
    return t->n == n && t->kind != TK_STRING && t->kind != TK_QIDENT && strncasecmp(t->p, w, n) == 0;
}

/* Does the message end in ": name"? The name, else NULL. */
static const char *named(const DbError *err, const char *before) {
    const size_t n = strlen(before);
    return strncmp(err->message, before, n) == 0 ? err->message + n : NULL;
}

static const char *function_hint(const char *name) {
    char want[72];
    const size_t n = strlen(name);
    if (n + 3 > sizeof want) return NULL;
    want[0] = '|';
    for (size_t i = 0; i < n; i++) want[i + 1] = (char)(name[i] >= 'A' && name[i] <= 'Z' ? name[i] + 32 : name[i]);
    want[n + 1] = '|', want[n + 2] = 0;
    for (size_t i = 0; i < sizeof functions / sizeof *functions; i++) {
        if (strstr(functions[i].names, want)) return functions[i].hint;
    }
    return NULL;
}

static const char *word_hint(const char *text, size_t len, size_t start, size_t place) {
    enum { DEEP = 32 };
    if (place + 1 < len && text[place] == ':' && text[place + 1] == ':') return "CAST(x AS INTEGER) instead of x::integer; a text that is a vector or a time needs no cast";
    Token first = {0}, earlier = {0}, before = {0}, at = {0}, after = {0}, open[DEEP] = {{0}};
    int depth = 0;
    Lexer lx;
    lexer_init(&lx, text, len);
    lx.pos = (uint32_t)start;
    for (Token t = lexer_next(&lx); t.kind != TK_EOF && t.off < place; t = lexer_next(&lx)) {
        if (!first.p) first = t;
        if (tok_is_op(&t, "(") && depth < DEEP) open[depth++] = before;
        if (tok_is_op(&t, ")") && depth) depth--;
        earlier = before, before = t;
        if (t.kind == TK_ERROR) return NULL;
    }
    lx.pos = (uint32_t)place;
    at = lexer_next(&lx);
    if (at.kind == TK_ERROR && at.n == 0) at.n = 1;
    if (at.kind == TK_ERROR) lx.pos = (uint32_t)(at.off + 1);
    after = lexer_next(&lx);
    if (after.kind == TK_ERROR && after.n == 0) after.n = 1;
    if (before.kind == TK_STRING && at.off == before.off + before.n) return "a quote in a text is written twice: 'it''s'";
    if (earlier.p && tok_is_kw(&earlier, "DEFAULT") && tok_is_op(&at, "(")) {
        return "an expression stands in brackets after DEFAULT: DEFAULT (datetime('now')), DEFAULT (lower(hex(randomblob(16)))); DEFAULT CURRENT_TIMESTAMP needs none";
    }
    for (size_t i = 0; i < sizeof words / sizeof *words; i++) {
        if (words[i].first && !(first.p && same(words[i].first, &first))) continue;
        if (words[i].call && !(depth && same(words[i].call, &open[depth - 1]))) continue;
        if (words[i].before && (words[i].before[0] ? !(before.p && same(words[i].before, &before)) : before.p != NULL)) continue;
        if (words[i].at && !(at.p && same(words[i].at, &at))) continue;
        if (words[i].after && !(after.p && same(words[i].after, &after))) continue;
        return words[i].hint;
    }
    return NULL;
}

/* Does the statement ask … MATCH '[0.1, …]', as sqlite-vec's tables take it? */
static bool matches_vector(const char *text, size_t len, size_t start) {
    Lexer lx;
    lexer_init(&lx, text, len);
    lx.pos = start;
    bool match = false;
    for (Token t = lexer_next(&lx); t.kind != TK_EOF && t.kind != TK_ERROR; t = lexer_next(&lx)) {
        if (match && t.kind == TK_STRING && t.n > 2 && t.p[1] == '[') return true;
        match = tok_is_kw(&t, "MATCH");
    }
    return false;
}

void db_error_dialect_hint(DbError *err, const char *text, size_t len, size_t start) {
    const char *hint = NULL, *name;
    if (!err->code) return;
    if ((name = named(err, "no such function: "))) {
        hint = function_hint(name);
    } else if ((name = named(err, "no such table: "))) {
        for (size_t i = 0; i < sizeof names / sizeof *names && !hint; i++) {
            const size_t n = strlen(names[i].part);
            if (strncasecmp(name, names[i].part, n) == 0 && (strchr("._", names[i].part[n - 1]) || !name[n])) hint = names[i].hint;
        }
    } else if ((name = named(err, "no such column: ")) || (name = named(err, "no such module: "))) {
        for (size_t i = 0; i < sizeof columns / sizeof *columns && !hint; i++) {
            if (strcasecmp(name, columns[i].name) == 0) hint = columns[i].hint;
        }
        if (!hint && strncmp(err->message, "no such module", 14) == 0 && err->off < len) hint = word_hint(text, len, start, err->off);
        if (!hint && err->off < len && text[err->off] == '"') {
            const DbError was = *err;
            db_error_hint(err, "a text stands in single quotes: '%s'; in double quotes it is a name%s%s", name, was.hint[0] ? ": " : "", was.hint);
        }
    } else if (strstr(err->message, "function MATCH") && matches_vector(text, len, start)) {
        hint = "the nearest vectors: SELECT … FROM t ORDER BY vec_distance_cosine(emb, '[…]') LIMIT 5; CREATE VECTOR INDEX makes it fast";
    } else if (strstr(err->message, "arguments to function count()")) {
        hint = "count(*), count(x) or count(DISTINCT x); of several columns: SELECT count(*) FROM (SELECT DISTINCT a, b FROM t)";
    } else if (strcmp(err->code, "syntax_error") == 0 && err->off < len) {
        hint = word_hint(text, len, start, err->off);
    }
    if (!hint) return;
    const DbError was = *err;
    const bool syntax = strcmp(err->code, "syntax_error") == 0; /* (what was expected and found: first) */
    if (!was.hint[0]) db_error_hint(err, "%s", hint);
    else db_error_hint(err, "%s; %s", syntax ? was.hint : hint, syntax ? hint : was.hint);
}
