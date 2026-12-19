-- DROP INDEX of an unknown name: closest index name and the list of
-- indexes (named, unique and vector); none at all: a generic hint.
DROP INDEX x;
CREATE TABLE t (a, v VECTOR(2), u UNIQUE);
CREATE INDEX t_a ON t(a);
CREATE UNIQUE INDEX t_au ON t(a, u);
CREATE VECTOR INDEX t_v ON t(v) METRIC l2;
DROP INDEX t_b;
DROP INDEX nothing_like_it;
DROP INDEX t_v;
DROP INDEX t_v;
DROP INDEX IF EXISTS t_v;
