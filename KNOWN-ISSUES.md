# Known issues

This document tracks defects we've confirmed in the bundled TidesDB engine
that affect `tidesdb-mysql` users.

## Current: bundled on TidesDB v10.3.0 — unpatched, no issues open

The engine is pinned to **TidesDB v10.3.0** and ships unpatched as of release
**v0.6.7**. Releases v0.6.5 and v0.6.6 carried one patch,
`0003-txn-get-latest-write-base.patch`, for the fix below; v10.3.0 includes it
upstream. The v0.5.0 patch and the bulk-loader issue below are both resolved
by the engine's move from a fingerprint reservation table to exact per-key
claims in v10.1.0. Their write-ups are kept as a record.

No issue is open.

Setting `tidesdb_max_open_sstables` below the live SSTable count is a
**limitation**, not a stall any more; see the section on the open-file budget.

### FIXED in v0.6.5: with pessimistic locking, a transaction that had written failed at COMMIT

**Severity:** medium. **Status:** fixed in v0.6.5
([#42](https://github.com/EvgeniyPatlan/tidesdb-mysql/issues/42)). v0.6.5 and
v0.6.6 carried the engine patch `0003-txn-get-latest-write-base.patch`; from
v0.6.7 the engine calls come from TidesDB v10.3.0
([tidesdb/tidesdb#711](https://github.com/tidesdb/tidesdb/pull/711)).

With `tidesdb_pessimistic_locking=ON`, a transaction that had already written
and then updated or deleted a row by primary key failed at `COMMIT` with error
1180 (`Lock deadlock; Retry transaction`) whenever another transaction had
changed that row after its snapshot, whether or not it had waited for the row
lock. The whole transaction was lost. InnoDB reads the latest committed row
under the lock and commits.

The cause was in the engine. At `SNAPSHOT` a write is checked at commit against
the transaction's snapshot, which is fixed when it begins. The plugin could
only move it by restarting the transaction, which it already did while the
transaction had written nothing (v0.6.2); once it held writes there was no way.

The patch adds two engine calls. `tidesdb_txn_get_latest` reads the newest
committed version of a key; `tidesdb_txn_set_write_base` tells the engine a
write of a key is based on that read, so it is checked only against versions
committed after the read (after the first one, when the transaction reads the
key again). Under the row lock the plugin reads the row with the
first. It gives the base to the row's data key and to its secondary-index
entries, which every writer commits together with the row, and only when the
row it replaces is byte for byte the row the locking read returned. A write
built from any other read of the row (a scan or a secondary-index lookup, at
the snapshot) keeps the snapshot check, and so does a writer that ignores the
row lock and commits after the locking read: those still fail, so no update
is lost. A plain `SELECT` still reads the snapshot; `SELECT ... FOR UPDATE`
reads the latest row, as in InnoDB. Encrypted tables keep the old behaviour.

Still a conflict rather than a wait: an `INSERT` of a primary key another
transaction inserted after the snapshot, and writes through a secondary index
or a scan, which take no row lock.

Test: `tidesdb_pessimistic_current_read`.

### FIXED in v0.6.4: large statements inside a transaction were committed part way

**Severity:** high. **Status:** fixed in v0.6.4, plugin-side
([#39](https://github.com/EvgeniyPatlan/tidesdb-mysql/issues/39)).

Bulk `INSERT` (`INSERT ... SELECT`, multi-row `INSERT`, `LOAD DATA`) and bulk
`DELETE` committed the engine transaction every 500 operations
(`maybe_bulk_commit`), counting each secondary-index entry as an operation.
They did so inside `BEGIN ... COMMIT` and with `autocommit=0` too, so once a
statement crossed 500 operations:
- `ROLLBACK` left its rows (or its deletions) in place, together with every
  earlier write of the transaction;
- other connections saw those writes before `COMMIT`;
- `ROLLBACK TO SAVEPOINT` could not undo them, and a failed statement rolled
  back the whole transaction instead of only itself.

On a table with four secondary indexes this took about 100 rows. Bulk
`UPDATE` was not affected.

Inside a multi-statement transaction the plugin now keeps every statement in
the one engine transaction, as InnoDB does. TidesDB 10 has no cap on a
transaction's size; the cost is the memory its write set takes until `COMMIT`
(about 90 MB more for a 1M-row `INSERT ... SELECT` with one secondary index).
Autocommit statements and DDL that copies rows (`ALTER TABLE ... COPY`,
`CREATE TABLE ... SELECT`) still commit every 500 operations.

Test: `tidesdb_rollback_large_txn`.

### LIMITATION: an open-file budget below the SSTable count slows reads and index builds

**Status:** the stall reported in
[#12](https://github.com/EvgeniyPatlan/tidesdb-mysql/issues/12) no longer
reproduces (closed). With the default budget nothing below applies. Index
builds no longer fail here; they wait
([#35](https://github.com/EvgeniyPatlan/tidesdb-mysql/issues/35), fixed in
v0.6.3).

Every SSTable, value-log and WAL file a reader or a compaction job opens goes
through one budget of file descriptors, `tidesdb_max_open_sstables`. Up to
v0.6.0, once the live SSTable count was well above the budget, compaction jobs
kept failing for lack of slots, nothing was merged away, and throughput
collapsed to near zero for good. Upstream also fixed compaction in that state
in TidesDB v10.2.2
([tidesdb/tidesdb#708](https://github.com/tidesdb/tidesdb/issues/708)).

**Measured** (sysbench `oltp_read_write`, 16 tables x 1M rows, 64 threads,
binary log on, the same data directory with about 950 SSTables, 10 minutes
each):

| release, budget | throughput | lock-wait timeouts |
|---|---|---|
| v0.5.0, 256 | 0.84 tps, stalled | 12,693 |
| v0.6.1, 256 | 26.9 tps | about 77 per second |
| v0.6.2, 256 | 26.1 tps | about 72 per second |
| v0.6.2, 4096 (the default since v0.6.0) | 152.3 tps | 2 in total |

v0.6.1 already behaved like v0.6.2 here, so the recovery cannot be credited
to TidesDB v10.2.2 alone.

**What still happens with a budget below the SSTable count:**
- Reads wait for a file slot and time out with `ER_LOCK_WAIT_TIMEOUT` (1205),
  and throughput is a fraction of normal.
- `CREATE INDEX` / `ADD INDEX` waits for file slots, up to the session's
  `lock_wait_timeout` (KILL ends it), and then fails with the retryable
  `ER_LOCK_WAIT_TIMEOUT`. Each build holds all of its table's SSTables open
  while it scans, so concurrent builds take turns. A table with more SSTables
  than the whole budget cannot be indexed at all; the build says so at once.
  In v0.6.2 and earlier these builds failed with `ER_INTERNAL_ERROR` instead:
  10 of 16 during a sysbench load at budget 256, all 16 completing with the
  fix (#35).

**Keep the budget above the SSTable count.** The default of 4096 (still reduced
to fit `open_files_limit`) covers this workload. For more SSTables, raise both,
for example `tidesdb_max_open_sstables=16384` with `open_files_limit=65535`.
Watch the count with `find <datadir>/.tidesdb -name '*.klog' | wc -l`.

### Write conflicts are reported, not hidden: behaviour since the #24 fix

Before the fix, autocommit statements and `READ COMMITTED` transactions ran at
the engine's `READ_COMMITTED`, which checks nothing at commit. Concurrent
read-modify-write updates of one row (`UPDATE t SET v = v + 1 ...`) then
**silently lost updates**: every statement reported success, and up to 90% of
the increments were gone
([#24](https://github.com/EvgeniyPatlan/tidesdb-mysql/issues/24)).

Every statement that writes now runs at `SNAPSHOT`, where the first committer
wins. What that changes for clients:

- **Contended writes fail with a retryable error instead of losing data.**
  This applies to autocommit too. The error is 1180 (`Got error 149 - 'Lock
  deadlock; Retry transaction' during COMMIT`) or 1213, the same as explicit
  transactions already returned. Retry the statement or the transaction. The
  server does not retry autocommit statements by itself.
- **`READ COMMITTED` keeps the view it had at its first write.** A `READ
  COMMITTED` transaction sees each newly committed change until it writes.
  From its first write onwards (or its first `SAVEPOINT`), its later statements
  read that write's snapshot and no longer see newer commits; InnoDB would show
  them. Updating a row that another connection changed after that point fails
  with a conflict rather than overwriting it.
- **`tidesdb_pessimistic_locking=ON`.** An update that finds its row by
  primary key waits for the row lock, then reads the committed row and
  succeeds, as on InnoDB. Since v0.6.2 that holds whether or not it had to
  wait for the lock, and since v0.6.5 also when the transaction
  has already written. Writes through a secondary index or a scan can still
  return a conflict error.

  The row locks cover only primary-key lookups and `INSERT` with a user
  primary key.
- **Tables with a FULLTEXT index:** every write updates one shared metadata
  key, so concurrent writers to the same such table conflict with each other.
  Before the fix those updates to the index statistics were silently lost.

**Fixed in v0.6.2 ([#25](https://github.com/EvgeniyPatlan/tidesdb-mysql/issues/25)):**
two concurrent transactions that inserted the same value into a `UNIQUE`
secondary index under different primary keys both committed. Each write of a
`UNIQUE` value now also claims the bare value, so the second commit fails with
a retryable conflict. The original write-up: two such transactions both
commit. The engine claims
the index entry keys, which differ because each includes the primary key, so
neither commit conflicts with the other. The table then holds the duplicate,
an index lookup finds only one of the two rows, and `CHECK TABLE` still
reports OK. This predates the #24 fix.

### RESOLVED (retired in v0.6.0): `0001-reservation-retirement-floor.patch` — conflict-free commits refused

**Status:** the code this patched no longer exists; TidesDB v10.1.0 replaced
the reservation table with exact per-key claims. The patch is kept as
`docker/patches/tidesdb/0001-reservation-retirement-floor.patch.disabled`.
`tidesdb_write_pressure`, which failed on the unpatched v10.0.1 engine, passes
on unpatched v10.2.1.

**Severity:** high — aborts transactions that have no conflict, on workloads
with no concurrency at all.

TidesDB 10 added a first-committer-wins reservation table: 2^20 slots indexed
by the low bits of a key hash, each packing a 16-bit fingerprint with a commit
sequence. When two unrelated keys land in one slot, the fingerprint is what
distinguishes a real same-key writer from the collision. It only gets to decide
if the slot's current occupant can be retired, and the bound deciding that was
wrong in two ways:

- It counted the committing transaction itself. That transaction has already
  weighed its whole write set against its own read versions, so it is never the
  reader the bound is protecting; counting itself only barred it from evicting
  records nothing else wanted. Snapshots are drawn one below the highest
  assigned sequence, so the previous commit on the same connection always sat
  above the next transaction's snapshot — permanently unretirable.
- It read `published_min_snapshot`, which is maintained for the compaction GC
  floor. That consumer wants the value to err low; this one needs the opposite,
  because low makes occupants look unretirable and refuses good commits. It is
  also stale between compaction scans and zero before the first one, since the
  publishing call has a single caller.

**Symptom:** `ERROR 1180 ... Got error 149 - 'Lock deadlock; Retry transaction'`
on `COMMIT`, on a single connection, with no other writer on the server. A
1000-transaction single-connection loop (4 UPDATEs + 1 DELETE + 1 INSERT over
5000 rows with a secondary index) produced 2 such aborts; with the patch, 0
over 5000 transactions.

**Fix:** take the exact minimum over the *other* live transactions. The
registry also gained a live count so the common single-writer case answers
without walking all 32 shards, which keeps single-threaded commit throughput
where it was.

Sent upstream; drop the patch once it lands.

### RESOLVED in v0.6.0 (TidesDB v10.2.1): concurrent bulk loaders took false conflicts and failed

**Status:** gone with the per-key claims of TidesDB v10.1.0. The reproducer
below (a HammerDB TPROC-C build, 10 warehouses, 4 loaders), which hung at about
40% every time on v0.5.0, completes on v0.6.0 with no `bulk mid-commit` warning
and no conflict. The original write-up follows.

**Severity:** high for multi-threaded bulk loading; no effect on ordinary OLTP.
**Status:** upstream design limitation. Our patch above fixes one half of it;
this is the half that remains. Not fixable plugin-side without giving up
conflict detection that users are entitled to.

**Symptom.** A bulk load run by several connections at once fails partway
through, with a statement error and this in the error log:

```
[Warning] [TIDESDB] bulk mid-commit failed rc=-7; the engine has already
          aborted this transaction, so the statement is rolled back rather
          than retried
```

`-7` is `TDB_ERR_CONFLICT`. It is reported even when the loaders write
completely disjoint keys and no real conflict is possible. A client that does
not retry the statement simply stops; a HammerDB TPROC-C schema build at 10
warehouses with 4 loader threads hangs at roughly 40% loaded, every time. The
same build on the previous release completes.

**Mechanism.** TidesDB 10 detects write-write conflicts with a
first-committer-wins reservation table: 2^20 slots indexed by the low bits of
a key hash, each holding a 16-bit fingerprint of that hash plus the commit
sequence. Two unrelated keys can land in one slot. The fingerprint is what
distinguishes a real same-key writer from that collision, but it is only
consulted when the slot's current occupant can be retired:

```c
if (cseq > read_base && (TDB_MVCC_RES_FP(cur) == myfp || cseq > min_snapshot))
    return 0;   /* conflict */
```

`min_snapshot` is the oldest snapshot any live transaction holds. With several
loaders running concurrently that floor sits well behind the newest commits,
so almost every occupant is unretirable, the fingerprint stops deciding
anything, and a mere collision becomes a refused commit. The more concurrent
writers, the wider the window and the more often it fires.

**Why the arm cannot simply be deleted.** It is load-bearing. Claiming a slot
evicts whatever record was there, and that record is what a later writer of
the *colliding* key would have used to notice a conflict of its own. If the
evicting transaction's sequence has fallen below the floor by the time that
writer commits, the conflict is missed rather than merely mis-reported. A
missed conflict is a lost update, which is far worse than a spurious abort.
Trusting the fingerprint unconditionally trades a loud wrong answer for a
silent one.

Fixing it properly is a design change in the engine -- a larger table, chained
slots, or storing enough of the key to verify a collision -- not a patch we
should improvise into a vendored dependency.

**Why there is no plugin-side workaround.** The obvious one is to run bulk DML
at `READ COMMITTED`, where reservations are not taken at all. It was tried and
reverted. `maybe_bulk_commit` already resets to `READ COMMITTED` after each
mid-statement commit, so only the first batch of a statement is exposed, and
closing that gap looked free. It is not: MySQL routes a plain `INSERT` inside
`START TRANSACTION` through `start_bulk_insert`, so the change silently
removed conflict detection from ordinary transactional inserts. Two
transactions inserting the same primary key stopped conflicting and became
last-writer-wins. `tidesdb_insert_conflict` and `tidesdb_concurrent_conflict`
caught it immediately.

**What this means in practice.**

- **Single-connection work is unaffected.** Reservations only fire at
  `SNAPSHOT` isolation and above, and one connection committing in a loop no
  longer takes false conflicts at all since the patch above.
- **Concurrent OLTP takes a large volume of spurious conflicts.** Measured on
  a TPC-C mix, 8 connections, 10 warehouses, three minutes: **4380** conflicts
  on v0.5.0 against **1** on v0.4.1 for the identical workload. They are spread
  evenly across every connection and sustained for the whole run, which is the
  signature of hash collisions rather than genuine row contention -- real
  contention would concentrate on the hot per-warehouse rows.

  A client that retries makes progress regardless: that run completed and
  posted higher throughput than the v0.4.1 baseline. But the retries are
  wasted work, and an application that treats a deadlock error as fatal will
  see failures where v0.4.1 saw none.
- **Multi-threaded bulk loading can fail outright**, because a bulk statement
  that takes a conflict mid-commit cannot be replayed: `mysqlslap
  --concurrency`, a parallel `mysqldump` restore, a TPC-C loader, any `LOAD
  DATA` fan-out.
**Mitigations**, in the order worth trying:

1. **Run at `READ COMMITTED`.** This avoids the problem completely rather than
   working around it: reservations are only taken at `SNAPSHOT` isolation and
   above, so at read committed the colliding code path is never entered.
   Verified at scale -- a 100-warehouse TPC-C run, 16 concurrent connections,
   five minutes measured, logged **zero** conflicts, against roughly 4,400 for
   a comparable run at the default isolation.

   ```
   --transaction-isolation=READ-COMMITTED
   ```

   The trade is real and you should make it deliberately: read committed gives
   up write-write conflict detection, so two transactions updating the same row
   resolve last-writer-wins instead of one being refused. Many MySQL
   deployments already run this way, and InnoDB users often prefer it, but it
   is a weaker guarantee than the default. MySQL's default `REPEATABLE READ`
   maps to TidesDB `SNAPSHOT`, which is what engages the reservations.

2. **Load with a single connection.** Verified at both scales: a 10-warehouse
   schema build completes with one loader where four hang, and a 100-warehouse
   (~10 GB) build completes single-threaded.

3. **Retry on `ER_LOCK_DEADLOCK` (1213) / error 1180.** The data is never
   wrong: the transaction aborts cleanly and nothing partial is kept, so a
   retry is safe.

**Reproducer.** `IMG=<image> WARE=10 BUILDVU=4 RUNVU=8 RAMP=1 DUR=3
./bench/hammerdb/run-hammerdb.sh`. Compare against the previous release with
the same command and a different `IMG=`; it completes and reports ~1783 NOPM.

**Related:** the same collision behaviour, in its single-connection form, is
what `0001-reservation-retirement-floor.patch` above fixes. That patch removed
the case where the floor was *never* advanced (published as zero before the
first compaction, and counting the committing transaction itself). What is
left is the case where the floor is real but simply older than the commits
being collided with, which concurrency makes routine.

### Retired patches

Both patches we used to carry are upstream and no longer applied:

- `0001-walfix.patch` (four durability bugs) — fixed in **v9.2.5**.
- `0001-bloomfix.patch` (the `bloom_filter_new` UAF, TidesDB **PR #626**) —
  landed upstream verbatim in **v9.3.0**.

The per-bug write-ups below are kept as a record and as a regression checklist
for future upgrades.

Handled plugin-side (see [CHANGELOG.md](CHANGELOG.md)):

- **Error code -14 changed meaning in v10.** It was `TDB_ERR_BUSY`
  (backpressure-stall timeout) through the 9.x line; it is now
  `TDB_ERR_TXN_EXPIRED`. The number is the same, so nothing fails to compile --
  `tdb_rc_to_ha` was updated by hand. v10 also adds `TDB_ERR_NO_SPACE` (-15),
  `TDB_ERR_TXN_ABORTED` (-16) and `TDB_ERR_TOO_OLD` (-17).
- **`TDB_ERR_LOCKED`** marks a read left unservable by contention, which the
  caller is expected to retry rather than surface. The plugin wraps the
  affected engine reads in a bounded retry (`plugin/tidesdb_retry.h`).
- The **active-memtable backpressure ceiling** (2x `write_buffer_size`) bounds
  the unbounded memtable growth that produced the WARE=100 OOM during v0.2.5
  validation; the plugin's `default_l0_queue_stall_threshold` default was
  lowered 20 -> 10 to match upstream now that this is the gating surface.

## Known limitations (carried into v0.6.0)

These are atomic-DDL participation limitations. They are not engine bugs — they are deliberate scope boundaries of the v0.4.0 contract, tracked here so operators know what to expect. Full write-up: [docs/v0.4.0-validation-report.md](docs/v0.4.0-validation-report.md) (*Known limitations*).

### 1. DDL: DD-commit / engine-commit two-phase-commit gap

**Narrowed in v0.5.0, and worth separating into two halves that used to be described as one.**

**DML is closed.** Through v0.4.x the engine had no durable prepare, so the plugin ran the whole commit inside the prepare hook. A crash between prepare and commit left writes durable in the engine and absent from the binlog with no way to find them, and a binlog flush that failed after a successful prepare left the engine holding data the server had discarded. TidesDB 10 has a real prepare: transactions prepare durably, stay invisible until phase two, and any left in doubt by a crash are resolved against the binlog at startup through the `recover` / `commit_by_xid` / `rollback_by_xid` hooks. `tidesdb_v10_prepared_recovery` covers both directions.

**DDL is not.** Creating, dropping and renaming a column family are not transactional engine operations — they are direct calls, not writes inside a transaction — so they cannot be carried by the prepare above. The window between the DD-side commit and the engine-side CF mutation therefore remains, and the next-startup `DdSyncReconciler` sweep is still what reconciles it, per the `tidesdb_orphan_action` sysvar (default `quarantine`). Closing this needs the SE-private DDL journal described in §6, not more 2PC.

Note also that the sweep this section relies on runs on a **manual trigger**, not at startup. See §5a.

### 2. DDSE callback stubs are inert

All eight DDSE entry points (`ddse_dict_init`, `dict_init`, `dict_recover`, `dict_cache_reset`, `dict_cache_reset_tables_and_tablespaces`, `dict_get_server_version`, `dict_set_server_version`, `is_dict_readonly`) are wired so the handlerton registers cleanly. Each logs once at INFO if invoked, then returns success. No production MySQL 9.7 code path drives them for an engine that does not host the data dictionary itself. They exist as forward-capability slots for a future "TidesDB hosts the data dictionary" project.

### 3. Legacy v0.3.x table SDI not auto-retrofitted on open

Pre-v0.4.0 tables have no `se_private_data` and no SDI blob in `__tidesdb_sdi`. The supported upgrade path is **`ALTER TABLE t ENGINE=TIDESDB`** per user table, which populates `se_private_data` and emits the SDI blob. Strict mode (`tidesdb_atomic_ddl_strict=ON`, the default) refuses to open legacy tables; setting it to `OFF` temporarily during upgrade allows opens with a warning. Auto-retrofit on open was considered and rejected — it would silently rewrite metadata for tables the operator may not have intended to touch.

**Interaction with the v0.5.0 format break.** This retrofit has to happen on the **old** server, before dumping. v0.5.0 cannot open a v0.4.x data directory at all — it refuses to start the engine (see [docs/upgrade-v0.5.0.md](docs/upgrade-v0.5.0.md)) — so there is no v0.5.0 server on which to run the `ALTER`. A v0.3.x user upgrading to v0.5.0 does the retrofit on v0.4.x, dumps, then loads into v0.5.0.

### 4. `mysqldump --tab` round-trip is smoke-tested only

The four SDI MTR tests exercise round-trip on the `__tidesdb_sdi` metadata CF, but a full `mysqldump --tab` end-to-end integration test is deferred to **v0.5.0**.

### 5. Run the suite against a Debug build; the Release image is reduced coverage

The crash-injection tests use `DBUG_SUICIDE` and are gated by `have_debug.inc`, so they do not execute on a Release build. This used to be written down as twelve tests that "skip on the Release image", with a Debug CI image listed as a follow-up.

That framing was the problem. Tests that quietly skip read as passes, and four real plugin defects accumulated behind them — including a reconciler whose engine-name comparison never matched, which made the whole subsystem inert, and status variables that were invisible because every one of them was missing its scope field.

**The expected way to run the suite is the local Debug tree** (`scripts/setup-workspace.sh` then `./mtr --suite=tidesdb`), where the crash-injection tests actually execute. The Release `tidesdb/mysql-mtr:9.7` image is the reduced-coverage path, not the default.

Two further gates only a Debug build reaches: `tidesdb_v10_prepared_recovery`, which crashes the server between prepare and binlog and again between binlog and engine commit, and the perf-instrumented build (`-DTIDESDB_PERF=1`), which runs four tests and seven unit tests the default build skips. Check for `[ skipped ]` in the MTR summary rather than reading the pass count alone.

### 5a. The reconciler sweep does not run at startup

`DdSyncReconciler::apply_delta` is gated off at plugin init and driven by a DBUG hook instead. The reason is DD warm-up timing: on the bootstrap thread the data dictionary's table cache may not yet list user tables, and an init-time sweep then classifies live tables as orphan CFs and quarantines them — observed, not theorised.

This matters because §1 and §6 both name that sweep as the recovery mechanism for their window. It is available, but an operator has to run it; it is not automatic. The principled fix is the `post_recover` handlerton hook, which runs after recovery with a warm DD.

### 6. COPY-ALTER fix is tactical

The v0.4.0 fix for the COPY-ALTER 2PC use-after-free (`tidesdb_flush_engine_txn_before_cf_mutation`, commit `0d7fe2c`) flushes the engine session txn at the top of `ha_tidesdb::rename_table` and `ha_tidesdb::delete_table`. This restores pre-flag-flip engine-layer ordering and preserves the atomic-DDL contract at the server / DD layer, but it gives up a narrow window (engine has committed; DD has not) — the sweep in §5a recovers it.

**Still open after v0.5.0, and the durable prepare does not close it.** The architecturally correct fix is an SE-private DDL journal, so CF rename and drop are themselves transactional alongside user data writes. TidesDB 10's prepare covers transactions, and CF create / drop / rename are not transaction operations, so they cannot ride on it. Deferred again.

## Verified fixed upstream in v9.3.0 (formerly our bloomfix patch)

### `bloom_filter_new()` use-after-free on its failure paths

**File:** `tidesdb/src/bloom_filter.c` (`bloom_filter_new`) +
`tidesdb/src/tidesdb.c` (`tidesdb_partitioned_merge` file_max split).
**Symptom:** a TPC-C run hit a general protection fault in a compaction
worker at `bloom_filter_add`, loading `bf->bitset` from a non-canonical
address. `bloom_filter_new` `malloc()`s the struct first, then runs four
post-malloc validators that on failure `free(*bf)` and return -1 **without
setting `*bf = NULL`**. Every caller checks the return value and clears
`bloom` itself except one — the file_max split path in
`tidesdb_partitioned_merge` — which under the right partition size left a
dangling pointer that the next `bloom_filter_add` faulted on (the freed
chunk could be recycled by another thread in between). The failure paths
are reached on `m`/`h`/`size_in_words` overflow or a `bitset` calloc
failure.
**Upstream (v9.3.0):** `bloom_filter_new` now sets `*bf = NULL` on all four
post-malloc failure paths, and the `tidesdb_partitioned_merge` file-max-split
caller checks the return value and logs a `TDB_LOG_WARN` on decline — the
exact change we had carried as `0001-bloomfix.patch`. A new
`bloom_filter_tests` case exercises each failure path and asserts the
post-condition.

## Verified fixed upstream in v9.2.5 (formerly our walfix patch)

These four bugs were patched against vendored v9.2.0 in the old
`0001-walfix.patch`. On migrating to v9.2.5 we verified each is fixed in
the upstream tree and dropped the patch. Applying the old patch to v9.2.5
would in fact be **harmful** (see #1) — it is kept here only as a record.

### 1. `convert_sync_mode()` had inverted case logic

**File:** `tidesdb/src/block_manager.c`, function `convert_sync_mode`.
**Symptom:** Plugin requested `sync_mode=FULL` but the engine silently
skipped per-write `fdatasync` (no `O_DSYNC`, no sync at all). The
function's `case 1` returned `BLOCK_MANAGER_SYNC_FULL` (mapping
`TDB_SYNC_INTERVAL → FULL`) and `case 2` fell through `default →
BLOCK_MANAGER_SYNC_NONE` (mapping `TDB_SYNC_FULL → NONE`). Inverted.
**Fix (v9.2.0 walfix):** rewrite the switch to map `0 → NONE`, `1 → NONE`
(interval is handled by engine's background flusher), `2 → FULL`.
**Upstream (v9.2.5):** the engine sync enum was **reordered** to
`TDB_SYNC_NONE=0, TDB_SYNC_FULL=1, TDB_SYNC_INTERVAL=2`, which makes the
existing `convert_sync_mode` switch (`0→NONE, 1→FULL, default→NONE`)
correct, and `TDB_SYNC_FULL` now equals `BLOCK_MANAGER_SYNC_FULL=1`.
**Warning:** because of this reorder, applying the old walfix
`convert_sync_mode` rewrite to v9.2.5 would map `FULL(1) → NONE` and
silently re-break durability — which is why the patch is retired, not
ported.

### 2. Multiple WAL `block_manager_open` sites passed the raw engine enum

**File:** `tidesdb/src/tidesdb.c`, lines 17269, 18600, 19174, 19190, 23298.
**Symptom:** Even after (1) was fixed, these call sites passed
`config->sync_mode` / `cf->config.sync_mode` / `umt_sync_mode` directly
to `block_manager_open` without going through `convert_sync_mode()`, so
the wrong enum value still reached the block manager.
**Fix (v9.2.0 walfix):** wrap each with `convert_sync_mode(...)`
(consistent with the klog/vlog open sites that already did so).
**Upstream (v9.2.5):** `block_manager_open` now calls
`convert_sync_mode()` **internally**, so call sites correctly pass the raw
engine enum and conversion happens in one place. Combined with the enum
reorder in #1, every WAL open resolves to the right mode whether or not
the caller wraps.

### 3. `tidesdb_create_column_family` unconditionally truncated the WAL

**File:** `tidesdb/src/tidesdb.c`, around line 18610.
**Symptom:** The function is invoked both for fresh `CREATE TABLE` and
during database open when an existing CF directory is rediscovered on
disk. It called `block_manager_truncate(new_wal)`, which wipes the WAL
to header-only — running **before** `recover_wals` had a chance to
replay it. Result: silent loss of every committed write on a hard
crash.
**Fix (v9.2.0 walfix):** replace with
`block_manager_validate_last_block(PERMISSIVE)`, which (a) writes the
header for a 0-byte file, (b) leaves a valid header-only file alone (fresh
CF case), and (c) forward-scans + sets `current_file_size` to the last
valid block (recovery case).
**Upstream (v9.2.5):** `tidesdb_create_column_family` now scans the CF
directory for an existing WAL and branches: an existing WAL gets
`validate_last_block(PERMISSIVE)` (preserved for recovery replay) and only
a genuinely fresh CF gets `block_manager_truncate`. Same outcome as our
fix, with the fresh-vs-existing distinction made explicit.

**Verification of (1)+(2)+(3):** MTR full tidesdb suite 61/61 PASS;
minimal repro (5 INSERTs → `docker kill -9` → restart → SELECT) returns
all 5 rows pre/post-restart; mixed 100-row `BEGIN/COMMIT` + 5-row
autocommit recovers 105/105.

### 4. SSTable cursor cached the wrong `block_size`, causing iterator to skip past `klog_data_end_offset`

**File:** `tidesdb/src/tidesdb.c`, four sites (lines ~10763, ~25279,
~25629, ~25636) that set `cursor->current_block_size = bdata_size` /
`= block_data_size` plus `cursor->block_size_valid = 1`.
**Symptom:** After heavy concurrent bulk writes + SIGKILL, tables
whose post-recovery `level 1` ended up with **two SSTables** (one
loaded from disk + one newly recovery-flushed) returned a tiny
fraction of their rows on full scans:
`tpcc__order_line` 2,669 of 3.18M (0.08%), `tpcc__stock` 717 of 1M
(0.07%). Tables with one SSTable were unaffected.
**Root cause:** the four sites cached the **cache-entry size**
(`bdata_size = cached_size - hdr_size`, i.e. decompressed block data
+ appended per-entry index entries) as the cursor's "current block
size". The next `block_manager_cursor_next` call used this inflated
value to advance `current_pos` by `header + bdata_size + footer` —
which can be HUGE (we measured deltas of 160 MB / 318 MB / 812 MB /
1.2 GB / 1.7 GB per cursor advance). `current_pos` then exceeded
`klog_data_end_offset` after 2–3 calls and `cursor_next` returned
`TDB_ERR_NOT_FOUND`, dropping the rest of the SSTable.
**Fix (v9.2.0 walfix):** removed the `current_block_size = bdata_size` /
`block_size_valid = 1` assignments at all four sites. The next
`cursor_next` call now `pread`'s the real 4-byte on-disk size header
— one cheap syscall per block, in the host page cache anyway.
**Upstream (v9.2.5):** the cursor path was rewritten to enforce the same
invariant more precisely — it caches `bmblock->size` (the real on-disk
size) only when a block was actually read from disk, and otherwise sets
`block_size_valid = 0` to force `cursor_next` to re-read the size header.
The old merge-advance site now likewise clears `block_size_valid`. Net
effect matches our fix while keeping the pread optimization when the size
is genuinely known.
**Verification:** MTR 61/61 PASS; recovery-diag post-fix shows full
row counts (`tpcc__order_line` 3,100,951, `tpcc__stock` 1,000,000,
`tpcc__orders_w1` per-district matches `district.d_next_o_id - 1`
exactly).

## How the bugs were found

All four were found via a single repeatable scenario: build a TPC-C
schema, run a brief NewOrder mix, `docker kill -9` mid-write, restart
on the same volume, compare row counts to the loader's claim
(`district.d_next_o_id`). The harness in `bench/hammerdb/`:

- `recovery-test.sh` — end-to-end pass/fail recovery verdict.
- `recovery-diag.sh` — captures pre-kill + T+0/T+30/T+60 row counts,
  TidesDB LOG, per-CF on-disk state, and (with instrumented binaries)
  per-source heap-pop / cursor traces.
- `run-all.sh` step 2 — includes recovery in the v0.2.3 suite.

Bug #4 was nailed across five focused instrumentation rounds. The
write side, metadata persistence, level array, iterator setup, and
heap pop all checked out. The bug was inside the cursor: a single
`fprintf` inside `block_manager_cursor_next` showed `current_pos`
jumping by 160 MB → 1.7 GB per call when the cursor's cached
`current_block_size` had been set from a cache-entry size by the
upstream lazy path.

### Verifying after a future TidesDB upgrade

```bash
cd bench/hammerdb
./recovery-diag.sh
# bench/results/recovery-diag-*/snapshots.txt -- post-restart counts
# must match `district.d_next_o_id - 1` for each (w, d).
```

`run-all.sh` runs the full suite (correctness baseline, recovery,
VU sweep, head-to-head vs InnoDB, TPROC-H, sustained) and generates
a self-contained `REPORT.md`.
