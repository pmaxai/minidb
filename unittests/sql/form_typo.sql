-- Syntax errors near the select list: a misspelled FROM (after * or as an
-- implicit alias followed by a name) gives "expected FROM, found 'FORM'"
-- at the typo; SELECT FROM t is a syntax error, not a column named FROM.
CREATE TABLE d (x);
SELECT * FORM d;
SELECT x FORM d;
SELECT x FRM d;
SELECT x FROM d;
SELECT FROM d;
SELECT x form FROM d;
SELECT x AS fro FROM d;
SELECT x frog, 1 FROM d;
SELECT d.* FORM d;
