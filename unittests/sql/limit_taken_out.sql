-- a LIMIT without ORDER BY in a subquery, view or WITH table: SQLite merges it with the query around, so an index with
-- the columns that one reads says which rows are the first
CREATE TABLE p(id integer primary key, name text, price real, n int);
WITH RECURSIVE i(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM i WHERE i < 30) INSERT INTO p SELECT i, 'n' || (97*i%31), i*1.5, i%4 FROM i;
CREATE INDEX i ON p(name);
select name from (select * from p limit 5);
select name from (select name, price from p limit 5);
select id, name from (select * from p limit 5);
select x.name from (select * from p where n > 1 limit 5) x;
with w as (select * from p limit 5) select name from w;
with w as (select * from p limit 5) select a.name, b.price from w a, w b where a.id=b.id;
select name from (select distinct name, n from p) limit 5;
select name from (select name, price, row_number() over () from p) limit 5;
select name from (select * from p order by n limit 5);
select upper(name), count(*) over () from (select * from p limit 5);
select name from (select * from p order by n limit 5);
create view five as select * from p limit 5;
select name from five;
select name from five order by name desc;
select id, (select count(*) from p b where b.name < five.name) from five;
select name from (select name, n from p union all select name, price from p limit 3);
select name from (select * from p limit 5) union all select 'x';
select name from (select * from p limit 5) where 1;
select name from p where id in (select id from (select * from p limit 3));
CREATE VIEW v AS SELECT id, name FROM p UNION ALL SELECT id, name FROM p;
CREATE VIEW w AS SELECT * FROM v UNION ALL SELECT id, name FROM p WHERE id < 3;
SELECT name FROM w LIMIT 4;
SELECT id FROM w WHERE name > 'n8';
