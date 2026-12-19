# Storage design (stage 6, prepares stage 10)

Status: design written 2026-12-18; `pager` is the first part to build.

## Goals and constraints

- One file `PATH` (extra files only as `PATH-…`). Durable once the JSON line
  of a COMMIT or autocommit statement is printed; opens correctly after
  `kill -9` at any moment. Page-based, a commit writes only changed pages.
- Databases larger than memory are not required: the executor keeps
  working on the in-memory tables (rows as `Row` blocks); the file is the
  durable image. Opening reads every table into memory once.
- Branches (stage 10) must be cheap: copy-on-write pages, a branch is a
  root pointer.

## File layout

- Page size 4096. Page 0 and page 1 are the two meta pages; all other pages
  are copy-on-write: a page referenced by the current meta is never
  overwritten.
- Meta page: magic `minidb\0` + format version, generation (u64),
  page_count (u32), catalog root (u32), checksum (64-bit FNV-1a of the
  meta bytes). At open, the valid meta (checksum ok) with the highest
  generation wins; a torn meta write fails its checksum and the other one
  is used. Pages past page_count are garbage from an unfinished commit.
- Commit = write all new pages (to free page numbers or appended),
  `fdatasync`, write the *other* meta page with generation + 1,
  `fdatasync`. Two syncs per commit.
- Free pages are not stored: opening walks every tree anyway (to load the
  tables), so free = not reached from the current meta. A page that commit
  K stops using may be reused from commit K + 1 on (commit K + 1's crash
  falls back to meta K, which no longer references it).

## Trees

- Catalog tree: one record per table (serialized schema: columns, types,
  NOT NULL, DEFAULT/CHECK texts, generated column expression + embed()
  model name and fingerprint, keys, plain and vector index definitions),
  its row-tree root, last_rowid and row count. (Files written before the
  generated-column fields were added read as corrupt; no compatibility
  is kept yet.)
- Row tree per table: B+tree keyed by rowid. Leaf = cells of (rowid,
  payload) where payload = serialized values (type tag + bytes; vectors as
  float32). Rows larger than about a quarter page continue in an overflow
  chain. Interior page = (child page, largest rowid) pairs.
- A change copies the leaf and the path to the root into new pages
  (copy-on-write), then the catalog record, then the meta.
- Bulk changes (more than ~1/8 of a table's rows, ALTER TABLE, a new
  table) rebuild the table's tree bottom-up from the sorted in-memory rows
  with full leaves: sequential writes, no per-row tree walks.

## In memory

- Each Table keeps its tree root and a change set since the last commit:
  rowids inserted/updated/deleted, or "rebuild". Transactions already copy
  a table on its first change (`Table.txn_new`); autocommit statements set
  the same change set. Commit applies the change sets, ROLLBACK drops them
  with the in-memory copies.
- Vector indexes that keep data (IVF, HNSW, later) store their structure
  in their own page chains, written when changed, so opening does not
  rebuild them. The contiguous in-memory vector block is built while the
  rows are loaded.

## Branches (stage 10)

Built so far: branches of in-memory databases (`branch.c`; a file refuses
CREATE BRANCH). Plan for files, written 2026-12-19 after reading store.c:

- **Format:** the meta root points to a branch tree (rowid 1 = list of
  (name, parent, catalog root)) instead of the catalog root. A commit
  rewrites the current branch's catalog, then the branch record, then the
  meta: one extra small page per commit. CREATE/DROP BRANCH are commits
  of the branch record only (CREATE reuses the source's catalog root:
  nothing else is written, so 100 branches cost ~100 small pages).
- **Freeing (the trap):** commit frees old pages eagerly (COW `pager_free`
  in bt_apply, `bt_free` of dropped/rebuilt trees and of the old catalog).
  A page shared with another branch must not be freed. Rule: while more
  than one branch exists, skip these frees (pages leak until the next
  sweep); a sweep = mark every page reachable from every branch's catalog
  and table roots, the rest is free. Sweep at open (already done by
  loading, extend it to all branches without loading rows: walk pages
  only) and after DROP BRANCH. With one branch left, eager freeing is
  safe again.
- **Memory:** load only the session's branch at open; USE BRANCH loads the
  target's tables on first use. Rows of a table whose tree root equals a
  loaded snapshot's root are shared (look up `db->snaps` by root) instead
  of read again. `Db.snaps` and `Db.cat_root` become per branch (swap them
  in `branch_use` like the catalog); commit_done may only free snapshots
  of the current branch.
- **Crash safety:** unchanged: the meta is written last, and pages the
  last committed meta can reach (through any branch) are never written.

## Modules

- `pager`: file open/create, page read/write, meta pages, commit (sync
  order above), page allocation (free set + append). Knows nothing about
  rows.
- `btree`: row tree and catalog tree on top of the pager (COW insert,
  delete, bulk build, full scan for loading).
- `store`: maps tables to trees (serialize schema and rows, load all at
  open, apply change sets at commit).
