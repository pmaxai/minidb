-- length() of text counts the characters before the first NUL, as
-- SQLite; blobs count bytes.
SELECT length('aaaa' || x'00'), length('ab' || x'00' || 'cd'), length('é' || x'00' || 'b'), length(x'00'), length(''), length(x'0000');
