-- Keys of paths and labels with escapes
SELECT json_extract('{"ab":1}', '$."a\u0062"'), json_extract('{"a\u0062":1}', '$.ab'), json_extract('{"a\u0062":1}', '$.a\u0062'), json_extract('{"a\u0062":1}', '$."a\u0062"'), json_extract('{"a\u0062":1}', '$."a\x62"');
SELECT json_extract('{"a\\b":1}', '$."a\\b"'), json_extract('{"a\\b":1}', '$."a\b"'), json_extract('{"a\\b":1}', '$.a\b'), json_extract('{"a\bb":2}', '$."a\bb"');
SELECT json_extract('{"a\"b":3}', '$."a\"b"'), json_type('{"a\nb":3}', '$."a\nb"'), json_extract('{"a\u0000b":4,"a":5}', '$.a'), json_extract('{"a\0b":4}', '$."a\u0000c"');
SELECT json_set('{"ab":1}', '$."a\u0062"', 0), json_set('{"x":1}', '$."a\u0062"', 0), json_set('{"x":1}', '$.a\u0062', 0), json_remove('{"a\u0062":1,"c":2}', '$.ab'), json_set('{}', '$."\x41"', 1);
SELECT '{"ab":1}' -> 'a\u0062', '{"x y":2}' ->> 'x y', '{"1.5":3}' -> 1.5, '{"x\"y":4}' ->> 'x\"y', '{"_a":5}' ->> '_a', '[7,8]' ->> '[1]', '[7,8]' -> '[#-1]', '{"é":9}' ->> 'é';
SELECT '{"x":1}' -> 'x"y';
SELECT '{"z":1}' -> 'x"y';
SELECT '{"z":1}' ->> '\';
SELECT '{"z":1}' ->> '';
SELECT key, value, path FROM json_each('{"a":{"b\u0063":[1,2]}}', '$.a."bc"');
