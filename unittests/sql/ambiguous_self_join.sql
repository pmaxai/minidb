-- The same table twice in FROM without aliases: t.x is ambiguous (found by
-- the fuzzer), unless USING merged x; SELECT 1 still works. As SQLite.
CREATE TABLE fa (id INTEGER PRIMARY KEY, g);
INSERT INTO fa VALUES (1, 2);
SELECT 1 FROM fa, fa;
SELECT fa.g FROM fa, fa;
SELECT fa.zzz FROM fa, fa;
SELECT fa.rowid FROM fa, fa;
SELECT g FROM fa, fa;
SELECT fa.g FROM fa, fa AS x;
SELECT fa.g FROM fa JOIN fa USING (g);
SELECT count(*) FROM fa JOIN fa ON fa.id = 1;
