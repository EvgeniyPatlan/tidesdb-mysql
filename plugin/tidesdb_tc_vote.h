/* Copyright (c) 2026 TidesDB Corp.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; version 2 of the License.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details. */

/* tidesdb_tc_vote.h
 *
 * Makes the server run prepare for a TidesDB-only transaction when the mmap
 * transaction-coordinator log (tc.log) is the coordinator, i.e. binlog off
 * (issue #11).
 *
 * The server skips prepare when a single participant is read-write, so an
 * optimistic conflict was first reported from the commit hook. By then
 * TC_LOG_MMAP::commit has logged the XID, and on a commit-hook error it returns
 * without unlog(). Each conflict leaked one tc.log slot until every COMMIT
 * blocked in TC_LOG_MMAP::overflow().
 *
 * A no-op second participant raises the read-write count to two. Conflicts are
 * then detected in tidesdb_prepare, before anything is logged. When TidesDB is
 * the only real writer, tidesdb_prepare commits in one phase there, so the
 * transaction costs one durable WAL write, as before; only a transaction that
 * also writes another engine pays for a durable prepare. */

#pragma once

#include "sql/transaction_info.h" /* Ha_trx_info */

class THD;

/* Register the no-op participant, read-only, for the current multi-statement
   transaction. Call it wherever TidesDB itself registers at session scope, so
   both entries are kept or dropped together by a savepoint rollback. Does nothing unless tc.log is the coordinator and this is not a user XA
   transaction (XA runs prepare itself). Idempotent; the server resets `vote`
   at commit and rollback. `vote` must outlive the transaction. */
void tdb_tc_vote_register(THD *thd, Ha_trx_info *vote);

/* Count the participant as read-write. Only for a transaction that wrote rows:
   a read-write entry makes COMMIT subject to read_only and FTWRL. */
void tdb_tc_vote_mark_write(Ha_trx_info *vote);

/* True when the vote is registered read-write and every other read-write
   participant of the session is `self` (TidesDB). Then the vote is the only
   reason the server runs prepare, and TidesDB can commit right there in one
   phase instead of writing a durable PREPARE record; see tidesdb_prepare. */
bool tdb_tc_vote_sole_writer(THD *thd, const Ha_trx_info *vote, const handlerton *self);
