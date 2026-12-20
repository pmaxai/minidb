-- embed() calls written in UPDATE ... SET and in INSERT ... VALUES rows
-- (not generated columns) are computed together before the rows run
-- (EmbedBatch): every vector must equal the text's embed() alone, with
-- duplicates, NULL, two models, a purpose and an expression argument;
-- a row's unknown function is reported before an earlier row's overflow.
CREATE TABLE d (id INTEGER PRIMARY KEY, body TEXT, v VECTOR(384), p VECTOR(256));
INSERT INTO d (body) VALUES ('red apples in a bowl'), ('the train leaves at noon'), ('red apples in a bowl'), (NULL), ('');
UPDATE d SET v = embed(body), p = embed(body || '!', 'potion');
SELECT id, vec_distance_l2(v, embed(body)) = 0, vec_distance_l2(p, embed(body || '!', 'potion')) = 0 FROM d;
UPDATE d SET v = embed(upper(body), 'minilm', 'query') WHERE id > 1;
SELECT id, vec_distance_l2(v, embed(upper(body), 'minilm', 'query')) = 0 FROM d;
INSERT INTO d (body, v) VALUES ('cold tea', embed('cold tea')), ('hot soup', embed('hot' || ' soup')), ('cold tea', embed('cold tea')), (NULL, embed(NULL));
SELECT id, vec_distance_l2(v, embed(body)) = 0 FROM d WHERE id > 5;
INSERT INTO d (body) VALUES (abs(-9223372036854775808)), (nosuch(1));
INSERT INTO d (body, v) VALUES ('a', embed('a', 'nomodel')), ('b', embed('b'));
SELECT count(*) FROM d;
