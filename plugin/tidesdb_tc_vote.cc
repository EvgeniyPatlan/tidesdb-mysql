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

#include "tidesdb_tc_vote.h"

#include "sql/handler.h"
#include "sql/sql_class.h"
#include "sql/tc_log.h"
#include "sql/xa.h"

namespace
{
int vote_noop(handlerton *, THD *, bool) { return 0; }
int vote_savepoint_noop(handlerton *, THD *, void *) { return 0; }
bool vote_can_release_mdl(handlerton *, THD *) { return true; }

/* Not a plugin: never initialised by the server, so it has no slot, does not
   count towards total_ha_2pc (recorded in tc.log) and takes no part in recovery.
   Session-scope registration never reads handlerton::slot. */
handlerton *vote_hton()
{
    static handlerton hton = [] {
        handlerton h{};
        h.state = SHOW_OPTION_YES;
        h.prepare = vote_noop;
        h.commit = vote_noop;
        h.rollback = vote_noop;
        h.savepoint_set = vote_savepoint_noop;
        h.savepoint_rollback = vote_savepoint_noop;
        h.savepoint_release = vote_savepoint_noop;
        h.savepoint_rollback_can_release_mdl = vote_can_release_mdl;
        return h;
    }();
    return &hton;
}
}  // namespace

void tdb_tc_vote_register(THD *thd, Ha_trx_info *vote)
{
    if (tc_log != &tc_log_mmap || vote->is_started()) return;

    Transaction_ctx *trn_ctx = thd->get_transaction();
    if (!trn_ctx->xid_state()->has_state(XID_STATE::XA_NOTR)) return;

    trn_ctx->register_ha(Transaction_ctx::SESSION, vote, vote_hton());
}

void tdb_tc_vote_mark_write(Ha_trx_info *vote)
{
    if (vote->is_started()) vote->set_trx_read_write();
}

bool tdb_tc_vote_sole_writer(THD *thd, const Ha_trx_info *vote, const handlerton *self)
{
    if (tc_log != &tc_log_mmap || !vote->is_started() || !vote->is_trx_read_write()) return false;
    for (auto const &ha_info : thd->get_transaction()->ha_trx_info(Transaction_ctx::SESSION))
    {
        if (!ha_info.is_trx_read_write()) continue;
        if (ha_info.ht() != self && ha_info.ht() != vote_hton()) return false;
    }
    return true;
}
