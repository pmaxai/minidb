-- Integer arguments read like sqlite3_value_int64: text by its leading
-- integer ('3.5e1' -> 3), in substr(), round(), bit operators and the
-- real path of %; arithmetic still converts text as a number.
SELECT substr(-2.5, '3.5e1'), substr('abcdef', '2.9'), substr('abcdef', ' 2'), substr(1e20, '3.5e1');
SELECT '3.5e1' & 7, ~'3.5e1', '7.9' << 1, '3.5e1' + 0, CAST('3.5e1' AS INTEGER);
SELECT '3.5e1' % 3, '12' % '3.5e1', -3 % '3.5e1', '1e3' % 7, 7.5 % '2.9', 7 % '2', 5.5 % 2;
SELECT substr(X'', 1), substr(X'', 1, 2) IS NULL, substr('', 1), substr('xyz', -9223372036854775808), substr('xyz', -9223372036854775808, 2);
SELECT replace(3, '', 1), typeof(replace(3, '', 1)), replace(X'4142', '', 'z'), typeof(replace(2.5, '', NULL));
SELECT round(2.567, '2.9'), round(2.567, '1e1');
