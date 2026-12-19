-- t('query') on an fts5 table = t with t MATCH 'query' (WHERE, or ON of a LEFT JOIN), as SQLite's table-valued form; t() = t; aliases, correlated arguments, bm25/rank
CREATE VIRTUAL TABLE ft USING fts5(a, b);
INSERT INTO ft VALUES ('hello world', 'x'), ('foo bar', 'hello'), ('baz', 'qux');
CREATE TABLE d(id, w); INSERT INTO d VALUES (1, 'hello'), (2, 'foo'), (3, 'nothing');
SELECT * FROM ft('hello');
SELECT a, bm25(ft) FROM ft('hello') ORDER BY rank;
SELECT * FROM ft();
SELECT * FROM ft('hello', 'x');
SELECT x.a FROM ft('foo') AS x;
SELECT d.id, ft.a FROM d JOIN ft(d.w) ON 1 ORDER BY 1;
SELECT d.id, ft.a FROM d LEFT JOIN ft('hello') ON d.id = 1 ORDER BY 1;
SELECT * FROM ft('hello') WHERE a MATCH 'world';
SELECT * FROM ft('a:hello');
SELECT (SELECT count(*) FROM ft(d.w)) FROM d;
SELECT * FROM ft(NULL);
