-- embed() with the default model (minilm, BERT encoder + mean pooling +
-- normalize): dims, NULL, the sentence-transformers example pair
-- (cosine 0.7553 there), and a text longer than 256 tokens.
SELECT vec_dims(embed('lost parcel')), embed(NULL), vec_dims(embed('x', 'minilm', 'query'));
SELECT round(1 - vec_distance_cosine(embed('A man is eating food.'), embed('A man is eating a piece of bread.')), 2);
SELECT round(vec_distance_l2(embed('lost parcel'), embed('lost parcel', 'minilm', 'document')), 6);
WITH RECURSIVE w(i, s) AS (SELECT 1, 'word' UNION ALL SELECT i + 1, s || ' word' FROM w WHERE i < 400)
SELECT vec_dims(embed(s)), round(vec_distance_cosine(embed(s), embed((SELECT s FROM w WHERE i = 300))), 6) FROM w WHERE i = 400;
