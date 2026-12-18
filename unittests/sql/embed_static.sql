-- embed() with the static model (potion): dims from the model, NULL in,
-- NULL out, unit length, unknown model, and per-row calls over a table.
SELECT vec_dims(embed('lost parcel', 'potion')), embed(NULL, 'potion');
SELECT round(vec_distance_l2(embed('Hello World', 'potion'), vector(vec_to_json(embed('hello world', 'potion')))), 6);
SELECT embed('x', 'nosuch');
CREATE TABLE d (id INTEGER PRIMARY KEY, body TEXT);
INSERT INTO d (body) VALUES ('my parcel never arrived'), ('the weather is sunny today'), ('where is my package');
SELECT id FROM d ORDER BY vec_distance_cosine(embed(body, 'potion'), embed('lost parcel', 'potion')) LIMIT 2;
SELECT round(vec_distance_l2(embed('', 'potion'), embed('lost', 'potion')), 6), round(vec_distance_l2(embed('café', 'potion'), embed('CAFE', 'potion')), 6);
