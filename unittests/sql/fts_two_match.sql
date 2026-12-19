CREATE VIRTUAL TABLE t USING fts5(body);
INSERT INTO t(body) VALUES ('lost parcel found'),('parcel box'),('lost box parcel parcel'),('found nothing'),('lost lost parcel');
SELECT rowid, round(bm25(t), 6) FROM t WHERE t MATCH 'lost' AND t MATCH 'parcel' ORDER BY rowid;
SELECT rowid, round(bm25(t), 6) FROM t WHERE t MATCH 'lost parcel' ORDER BY rowid;
SELECT rowid FROM t WHERE t MATCH 'lost' AND t MATCH 'parcel' ORDER BY rank;
SELECT rowid, highlight(t, 0, '[', ']') FROM t WHERE t MATCH 'lost' AND t MATCH 'box' ORDER BY rowid;
