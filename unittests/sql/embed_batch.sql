-- The rows of one INSERT/UPDATE have their embed() texts computed at once
-- on both cores (embed_prefetch). Every stored vector must equal a fresh
-- embed() of its text, with duplicate texts, NULL, '' and an expression
-- text argument; a missing model still gives no_such_model.
CREATE TABLE t (id INTEGER PRIMARY KEY, body TEXT, v VECTOR(384) GENERATED ALWAYS AS (embed(body, 'minilm')) STORED);
INSERT INTO t (body) VALUES ('the cat sat on the mat'), ('a dog barked loudly at night'), ('the cat sat on the mat'), (NULL), ('quantum physics is hard'), ('');
INSERT INTO t (body) VALUES ('a dog barked loudly at night');
SELECT id, round(vec_distance_cosine(v, embed(body, 'minilm')), 6) FROM t;
SELECT a.id, b.id, round(vec_distance_l2(a.v, b.v), 7) FROM t a, t b WHERE a.id < b.id AND a.body = b.body;
UPDATE t SET body = body || ' again' WHERE id <= 3;
SELECT id, round(vec_distance_cosine(v, embed(body, 'minilm')), 6) FROM t;
CREATE TABLE u (id INTEGER PRIMARY KEY, a TEXT, b TEXT, v VECTOR(384) GENERATED ALWAYS AS (embed(a || ' ' || b)) STORED);
INSERT INTO u (a, b) VALUES ('red', 'apples'), ('green', 'pears'), ('red', 'apples');
SELECT id, round(vec_distance_cosine(v, embed(a || ' ' || b)), 6) FROM u;
CREATE TABLE w (id INTEGER PRIMARY KEY, body TEXT, v VECTOR(384) GENERATED ALWAYS AS (embed(body, 'nosuchmodel')) STORED);
