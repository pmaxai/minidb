-- embed() with the default model (minilm, BERT encoder + mean pooling +
-- normalize): dims, NULL, the sentence-transformers example pair
-- (cosine 0.7553 there), and a text longer than 256 tokens.
SELECT vec_dims(embed('lost parcel')), embed(NULL), vec_dims(embed('x', 'minilm', 'query'));
-- (within 0.005: the bf16 products of bert_amx move it by ~0.001)
SELECT abs(1 - vec_distance_cosine(embed('A man is eating food.'), embed('A man is eating a piece of bread.')) - 0.7553) < 0.005;
SELECT round(vec_distance_l2(embed('lost parcel'), embed('lost parcel', 'minilm', 'document')), 6);
WITH RECURSIVE w(i, s) AS (SELECT 1, 'word' UNION ALL SELECT i + 1, s || ' word' FROM w WHERE i < 400)
SELECT vec_dims(embed(s)), round(vec_distance_cosine(embed(s), embed((SELECT s FROM w WHERE i = 300))), 6) FROM w WHERE i = 400;
-- a generated column records the model it uses: embed(x) becomes
-- embed(x, 'minilm') (see the generated_column hint)
CREATE TABLE docs (id INTEGER PRIMARY KEY, body TEXT, v VECTOR(384) GENERATED ALWAYS AS (embed(body)) STORED);
INSERT INTO docs (body) VALUES ('my parcel never arrived'), ('sunny weather'), ('where is my package');
SELECT id FROM docs ORDER BY vec_distance_cosine(v, embed('lost parcel')) LIMIT 2;
INSERT INTO docs (body, v) VALUES ('x', NULL);
