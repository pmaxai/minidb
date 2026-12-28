#!/usr/bin/env python3
"""Correlated subqueries keyed on the inner rowid / INTEGER PRIMARY KEY by an
outer column of any affinity (text, real, blob, NULL values), as scalar
subqueries, counts, EXISTS and with CAST, against sqlite3 (narrow.c
rowid_term: such a key is fixed per run, a lookup instead of a scan).

  tools/probe_corr_rowid.py [--bin B] [--seed S] [--rounds N]
"""
import random, sqlite3, subprocess, json, sys

from probe_options import options

OPT = options(30)
binp=OPT.bin
bad=tot=0
for seed in range(OPT.seed, OPT.seed + OPT.rounds):
    r=random.Random(seed)
    def val():
        k=r.random()
        if k<0.1: return 'NULL'
        if k<0.25: return f"'{r.randint(0,12)}'"
        if k<0.35: return f"{r.randint(0,12)}.0"
        if k<0.4: return f"{r.randint(0,12)}.5"
        if k<0.45: return "x'05'"
        if k<0.5: return f"' {r.randint(0,9)}'"
        return str(r.randint(-1,13))
    setup=["CREATE TABLE s (id INTEGER PRIMARY KEY, x, y TEXT)","CREATE TABLE t (c, d INTEGER, e TEXT, f REAL)",
           "INSERT INTO s VALUES "+", ".join(f"({i}, {val()}, {val()})" for i in r.sample(range(0,14),10)),
           "INSERT INTO t VALUES "+", ".join(f"({val()}, {val()}, {val()}, {val()})" for _ in range(40))]
    qs=[]
    for _ in range(40):
        oc=r.choice(['c','d','e','f'])
        k=r.random()
        if k<0.3: qs.append(f"SELECT rowid, (SELECT x FROM s WHERE s.id = t.{oc}) FROM t ORDER BY rowid")
        elif k<0.45: qs.append(f"SELECT rowid, (SELECT y FROM s WHERE t.{oc} = s.rowid AND s.x IS NOT NULL) FROM t ORDER BY rowid")
        elif k<0.6: qs.append(f"SELECT rowid, (SELECT count(*) FROM s WHERE s.id = t.{oc} + 1) FROM t ORDER BY rowid")
        elif k<0.75: qs.append(f"SELECT rowid FROM t WHERE EXISTS (SELECT 1 FROM s WHERE s.id = t.{oc}) ORDER BY rowid")
        elif k<0.85: qs.append(f"SELECT rowid, (SELECT x FROM s WHERE s.id = CAST(t.{oc} AS INTEGER)) FROM t ORDER BY rowid")
        else: qs.append(f"SELECT rowid, (SELECT max(id) FROM s WHERE s.id = t.{oc} OR s.id = t.d) FROM t ORDER BY rowid")
    out=subprocess.run([binp,'--json'],input=';\n'.join(setup+qs)+';\n',capture_output=True,text=True).stdout.strip().split('\n')
    db=sqlite3.connect(':memory:')
    for s in setup: db.execute(s)
    for q,o in zip(qs,out[len(setup):]):
        tot+=1
        ref=[[ (v.hex().upper() if isinstance(v,bytes) else v) for v in x] for x in db.execute(q).fetchall()]
        got=[[ (v['blob'] if isinstance(v,dict) else v) for v in x] for x in json.loads(o).get('rows',[])]
        if got!=ref:
            bad+=1
            if bad<=4: print('BAD',q,[x for x,y in zip(got,ref) if x!=y][:3],[y for x,y in zip(got,ref) if x!=y][:3])
print(tot,'queries',bad,'bad')
sys.exit(1 if bad else 0)
