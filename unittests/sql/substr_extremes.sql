-- Stage 2: substr() with start and length at the ends of 64 bits works as
-- SQLite's steps do, which wrap around (checked with sqlite3 3.53).
SELECT substr('abc', -9223372036854775808, 1e20) AS a, substr(' a b ', -9223372036854775808, 9223372036854775807) AS b;
SELECT substr('abc', -9223372036854775807, 9223372036854775807) AS a, substr(' a b ', -9223372036854775808, 1) AS b;
SELECT quote(substr(x'00ff10', -9223372036854775808, 9223372036854775807)) AS a, substr('abc', 2, -9223372036854775808) AS b;
SELECT substr('日本語x', -9223372036854775804, 9223372036854775805) AS a, substr('abc', 9223372036854775807, -9223372036854775807) AS b;
