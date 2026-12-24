-- 1000 arrays in one another are read, whatever is in the innermost; 1001 are not
CREATE TABLE d(n INT, x TEXT);
INSERT INTO d SELECT n, replace(printf('%0*d', n, 0), '0', '[') || '1' || replace(printf('%0*d', n, 0), '0', ']') FROM (SELECT 999 AS n UNION ALL SELECT 1000 UNION ALL SELECT 1001);
SELECT n, json_valid(x), json_error_position(x) FROM d;
SELECT n, length(json_extract(x, '$[0]')), length(json(x)), length(jsonb(x)), length(x -> '$[0][0]') FROM d WHERE n <= 1000;
SELECT count(*), max(length(fullkey)) FROM d, json_tree(d.x) WHERE n = 1000;
SELECT json(x) FROM d WHERE n = 1001;
SELECT json_extract(x, '$[0]') FROM d WHERE n = 1001;
-- SQLite's names for infinity and NaN, in letters of either case
SELECT json('[Inf, -inf, +INF, infinity, -Infinity, nan, QNaN, SNaN]'), json_valid('Inf'), json_valid('Inf', 2), json_valid('-NaN', 2), json_valid('[infx]', 2);
SELECT json_extract('{"a": inf}', '$.a') > 1e300, '[nan]' -> 0, typeof('[qnan]' ->> 0), '{inf: 1}' ->> 'inf';
-- where the text goes wrong
SELECT json_error_position('[-x]'), json_error_position('[01]'), json_error_position('[0x]'), json_error_position('[1e+]'), json_error_position('[truex]'), json_error_position('["a\qb\u12"]'), json_error_position('["abc'), json_error_position('[1, ');
