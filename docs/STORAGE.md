# Storage design (stages 6 and 10)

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
  page_count (u32), root (u32: the branch list tree, see "Branches"),
  the commit's page list (u32 count at byte 32, then u32 page + u64
  checksum each; count 0 in older files: nothing to check), checksum (64-bit FNV-1a of the
  meta bytes). At open, the valid meta (checksum ok) with the highest
  generation wins; a torn meta write fails its checksum and the other one
  is used. Pages past page_count are garbage from an unfinished commit.
- Commit = write all new pages (to free page numbers or appended),
  write the *other* meta page with generation + 1 and the list of the
  pages this commit wrote and still uses (page number + 64-bit checksum,
  up to 337), `fdatasync`: one sync per commit. Data and meta reach the
  disk in any order; at open, when both metas are valid, the newest one's
  listed pages are checked, and if one differs (power lost before the
  sync finished: the commit's line was never printed) the older meta is
  the image and the broken one is zeroed. Pages written and freed again
  in the same commit are not listed (the next commit may reuse them).
  A commit writing more pages lists none and syncs twice (data, then
  meta). Since 2026-12-20; before, every commit synced twice
  (single-row commits 1.46 -> 1.07 s per 10,000 in the bench).
- The pages a commit writes wait in the pager (up to 1024, 4 MB) and go
  to the file in page order at the commit, each run of consecutive pages
  with one `pwritev` (reads of a waiting page are served from it; a
  rollback drops them). 10 INSERTs of 1000 vectors into an indexed table:
  55 -> 49 ms.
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
  is kept yet.) The record is: `CATALOG_FORMAT`, the tables (in creation
  order), the vector index definitions, the fts5 tables (name, CREATE
  text), then the creation order (each table's and index's creation
  number, store.c `enc_order`; renumbered from the counter at load).
  Each trailing part is optional: files that end before it load with
  the default (no fts5 tables; load order).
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

Built (2026-12-19; `branch.c`, `store.c`, `pager.c`):

- **Format:** the meta root is the branch list tree: its record (rowid
  1) = `ROOT_FORMAT` (2), count, then per branch (name, parent or NULL,
  catalog root), main first. A file written before branches has main's
  catalog tree as its root (first u32 of its record = `CATALOG_FORMAT`,
  1) and still opens; the next commit writes the new form. A commit
  writes the current branch's catalog tree, then a new branch list, then
  the meta. CREATE / DROP BRANCH are commits of the branch list only:
  CREATE reuses the source's committed catalog root, so nothing else is
  written.
- **Loading:** open loads every branch (`load_branches`: `branch_add` +
  `branch_use`, then back to main). A table whose tree root an earlier
  branch already loaded shares that snapshot's rows (`Snap.ncols` must
  match), so rows shared on disk are shared in memory. Marking during the
  load is the sweep at open: pages no branch reaches become free.
- **Freeing:** with one branch commit frees eagerly as before. With 2+
  branches a page may be shared, so `pager_keep_pages` makes `pager_free`
  ignore committed pages except those the current branch wrote after its
  last fork: the pager records owner (`Branch.id`) and a sequence number
  for each page allocated in the session (`pager_set_owner`), and a
  branch's `fork_seq` is the sequence when it was created or last
  branched from. Everything else waits for the next sweep: at open, and
  after DROP BRANCH (`store_sweep`: drop snapshots no table of any branch
  (or the BEGIN state) uses, mark the branch list, every catalog tree and
  every snapshot tree, free the rest). The branch list tree is only in
  the meta, so it is always freed. Snapshots another branch's table still
  has stay in `db->snaps` (`root_in_other_branch`).
- **Crash safety:** unchanged: the meta is written last, and pages the
  last committed meta can reach (through any branch) are never written.
- **Not done:** loading a branch only when it is first used (open time
  with many changed branches); per-page reference counts (pages loaded
  from the file are never freed eagerly while 2+ branches exist).

## Modules

- `pager`: file open/create, page read/write, meta pages, commit (sync
  order above), page allocation (free set + append). Knows nothing about
  rows.
- `btree`: row tree and catalog tree on top of the pager (COW insert,
  delete, bulk build, full scan for loading).
- `store`: maps tables to trees (serialize schema and rows, load all at
  open, apply change sets at commit).
