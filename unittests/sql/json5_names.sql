-- names without quotes with \\u escapes, and white space of more than a byte after them
SELECT json('{a\u0062:1}');
SELECT json('{"x":{a\u0062:1}}');
SELECT json_valid('{a\u0062:1}', 6);
SELECT '{a\u0062:1}' ->> 'ab';
SELECT '{a\u0062:1}' ->> -2;
SELECT '{ab:1}' ->> -2;
SELECT '{"x":{a\u0062:1}}' ->> -2;
SELECT '{"x":{a\u0062:1}}' ->> 1;
SELECT '{"x":{a\u0062:1}}' -> 'x';
SELECT '{"x":{a\u0062:1}, "y": 2}' -> 'y';
SELECT json('{a : 1, äb : 2}');
SELECT json('{\u0062c\u0063: 1}');
SELECT json('{a\u00: 1}');
SELECT json('{a\n: 1}');
SELECT json('{a\u0062');
SELECT json_extract('{x: {a\u0062:1, c: 2}}', '$.x.ab');
SELECT json_set('{x: {a\u0062:1, c: 2}}', '$.x.ab', 5);
SELECT jsonb('{a\u0062:1}');
SELECT key, value, fullkey FROM json_each('{a\u0062:1}');
SELECT json_valid('{a\u0062:1}', 1), json_valid('{a\u0062:1}', 2), json_valid('{a\u0062:1}', 4);
SELECT json_error_position('{a\u006:1}'), json_error_position('{a\u0062 1}');
SELECT json_patch('{a\u0062:1}', '{"ab": 2}');
SELECT json_group_object(key, value) FROM json_each('{a\u0062:1}');
SELECT json_remove('{a\u0062:1, z:2}', '$.ab');
-- paths have the keys as they are written
SELECT fullkey, key FROM json_tree('{"a	b":1, ''c\''d'':[2], "e\x09":{"f\v":3}, "\0":4, "g\n":5, ''h"i'':6, a\u0062:7}');
