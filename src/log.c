/*-------------------------------------------------------------------------
 *
 * log.c
 *      A leader-owned replicated log for pgBully.
 *
 * The log sits next to the key/value store and is built the same way, on
 * the one thing the Bully algorithm provides: a single agreed leader with a
 * monotonic term.
 *
 *   appends      are accepted only on the leader, which numbers entries
 *                densely from 1 and records the term each was written in.
 *                Appends are serialized, and the leader stores each entry
 *                in a transaction of its own, over a loopback connection,
 *                before it pushes the entry to anyone.  An append therefore
 *                takes effect at once and is not undone if the caller's
 *                transaction rolls back, exactly like nextval(); that is what
 *                keeps the indexes dense and every peer's copy matching the
 *                leader's.
 *
 *   replication  the appending backend then pushes the entry to every
 *                reachable peer.  A peer refuses an entry from a sender
 *                whose term is older than its own, so a deposed leader cannot
 *                write through it.  A peer takes an entry only if it holds
 *                the leader's entry just before it, so a peer that takes an
 *                entry holds the leader's log up to it; a different entry
 *                at the same index is replaced, with everything after it.
 *                A peer that lacks the entry before is sent what it lacks.
 *
 *   commit       an entry of the current term is committed once a majority
 *                of the configured nodes, the leader included, holds it,
 *                and every entry before it with it, as in Raft.  Followers
 *                learn the leader's commit index with every entry pushed to
 *                them and with every catch-up.
 *
 *   catch-up     the leader advertises its last index on every heartbeat;
 *                a follower that is behind pulls what it missed before
 *                answering a read, or at once with log_sync_with_leader().
 *                "Behind" is measured from the highest index below which the
 *                follower holds every entry, so a lost push is pulled even
 *                after later pushes arrived.
 *
 *   new leaders  Bully elects the highest reachable id, not the node with
 *                the longest log, so in each term, before it pushes a peer
 *                anything, a leader compares the peer's log with its own and
 *                takes the peer's entries where they win: a committed entry
 *                over one that is not, otherwise the higher term.  Without
 *                that, a node that was down while entries were committed, or
 *                that was cut off in a partition, could win the election on
 *                its id and overwrite them.
 *
 * What this is not: a consensus log.  Commit needs a majority to hold an
 * entry, but leadership is still decided by id, so a partition can elect a
 * leader on each side.  When it heals, the committed entries win and the
 * entries only a minority held may be replaced.  It suits ordered, cluster-scoped
 * events; it does not replace a consensus system for data that must never
 * be lost.
 *
 * The applied index -- how far the application has consumed the log -- is
 * kept in pgbully.log_state so that it survives a restart.  Unlike appends,
 * log_commit(), log_apply() and record_applied_index() are this node's own
 * bookkeeping and are part of the caller's transaction.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "catalog/namespace.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "libpq-fe.h"
#include "miscadmin.h"
#include "storage/lock.h"
#include "storage/lwlock.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"

#include "compat.h"
#include "pgbully.h"

PG_FUNCTION_INFO_V1(pgbully_replicate_entry);
PG_FUNCTION_INFO_V1(pgbully_log_append);
PG_FUNCTION_INFO_V1(pgbully_log_commit);
PG_FUNCTION_INFO_V1(pgbully_log_apply);
PG_FUNCTION_INFO_V1(pgbully_log_get_entry);
PG_FUNCTION_INFO_V1(pgbully_log_get_stats);
PG_FUNCTION_INFO_V1(pgbully_log_sync_with_leader);
PG_FUNCTION_INFO_V1(pgbully_get_applied_index);
PG_FUNCTION_INFO_V1(pgbully_record_applied_index);

PG_FUNCTION_INFO_V1(pgbully_rpc_log_apply);
PG_FUNCTION_INFO_V1(pgbully_rpc_log_since);

/* Advisory lock keys that serialize appends on the leader ("pgbl", 1). */
#define LOG_LOCK_KEY1   0x7067626C
#define LOG_LOCK_KEY2   1

/* -------------------------------------------------------------------------
 * Helpers
 * ------------------------------------------------------------------------- */

static void
require_shmem(void)
{
    if (!pgbully_attach_shmem())
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pgbully is not active"),
                 errhint("Add \"pgbully\" to shared_preload_libraries and "
                         "restart the server.")));
}

static bool
am_leader(void)
{
    bool        leader;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    leader = (PgbCtl->state == PGB_LEADER &&
              PgbCtl->leader_id == PgbCtl->my_node_id);
    LWLockRelease(PgbCtl->lock);

    return leader;
}

static void
require_leader(const char *what)
{
    int32       leader;

    if (am_leader())
        return;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    leader = PgbCtl->leader_id;
    LWLockRelease(PgbCtl->lock);

    if (leader == PGBULLY_NO_LEADER)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("cannot %s: this node is not the leader and no "
                        "leader is known", what),
                 errhint("Wait for an election to settle, then retry.")));

    ereport(ERROR,
            (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
             errmsg("cannot %s: this node is not the leader", what),
             errdetail("Node %d currently leads the cluster.", leader),
             errhint("Log entries must be appended on the leader.")));
}

static void
count_error(void)
{
    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    PgbCtl->log_errors++;
    LWLockRelease(PgbCtl->lock);
}

/* Run a query returning one bigint.  Caller must be inside SPI. */
static int64
spi_int64(const char *sql, int nargs, Oid *types, Datum *args)
{
    int64       v = 0;
    int         rc;

    rc = SPI_execute_with_args(sql, nargs, types, args, NULL, false, 1);
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        bool        isnull;
        Datum       d = SPI_getbinval(SPI_tuptable->vals[0],
                                      SPI_tuptable->tupdesc, 1, &isnull);

        if (!isnull)
            v = DatumGetInt64(d);
    }
    return v;
}

/*
 * The highest index below which this node holds every entry.  Caller must be
 * inside SPI.
 */
static int64
contiguous_index(void)
{
    return spi_int64(
        "SELECT CASE WHEN NOT EXISTS (SELECT 1 FROM pgbully.log WHERE log_index = 1)"
        "            THEN 0"
        "            ELSE (SELECT min(l.log_index) FROM pgbully.log l"
        "                   WHERE NOT EXISTS (SELECT 1 FROM pgbully.log m"
        "                                      WHERE m.log_index = l.log_index + 1))"
        "       END",
        0, NULL, NULL);
}

/*
 * Re-seed the shared counters from the table after a restart.  Caller must
 * be inside SPI.
 */
static void
log_ensure_seeded(void)
{
    int64       last;
    int64       committed;
    int64       synced;
    bool        needed;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    needed = !PgbCtl->log_seeded;
    LWLockRelease(PgbCtl->lock);

    if (!needed)
        return;

    last = spi_int64("SELECT coalesce(max(log_index), 0) FROM pgbully.log",
                     0, NULL, NULL);
    committed = spi_int64("SELECT coalesce(max(log_index), 0) FROM pgbully.log"
                          " WHERE committed", 0, NULL, NULL);
    synced = contiguous_index();

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (!PgbCtl->log_seeded)
    {
        if (last > PgbCtl->log_index)
            PgbCtl->log_index = last;
        if (committed > PgbCtl->log_commit_index)
            PgbCtl->log_commit_index = committed;
        if (synced > PgbCtl->log_synced)
            PgbCtl->log_synced = synced;
        PgbCtl->log_seeded = true;
    }
    LWLockRelease(PgbCtl->lock);
}

/*
 * Record that this node holds the entry at idx, and entries up to committed
 * are committed.  The contiguous mark moves only when idx is the very next
 * index, or, with contiguous set, whenever idx is past it.
 */
static void
note_log(int64 idx, int64 committed, bool contiguous)
{
    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (idx > PgbCtl->log_index)
        PgbCtl->log_index = idx;
    if (contiguous ? idx > PgbCtl->log_synced : idx == PgbCtl->log_synced + 1)
        PgbCtl->log_synced = idx;
    if (committed > PgbCtl->log_commit_index)
        PgbCtl->log_commit_index = committed;
    LWLockRelease(PgbCtl->lock);
}

/*
 * The marks a catch-up raises, kept until its transaction commits.
 *
 * A follower's catch-up stores the entries it pulls in the reader's
 * transaction.  Raising log_index, log_synced and log_commit_index at once
 * would outlive a rollback: the entries would be gone while shared memory
 * still said they were here, and with log_synced past them nothing would
 * ever fetch them again.  So log_catch_up() leaves them here and the commit
 * publishes them, only ever raising a mark.  A rollback, or rolling back to
 * a savepoint that recorded any of them, forgets them; the node then just
 * looks behind, and the next read catches up again.
 */
typedef struct DeferredLogMarks
{
    bool        set;
    int         level;          /* deepest nest level that recorded one */
    int64       index;
    int64       synced;
    int64       commit;
} DeferredLogMarks;

static DeferredLogMarks deferred_log;
static bool log_callbacks_registered = false;

static void
forget_log_marks(void)
{
    memset(&deferred_log, 0, sizeof(deferred_log));
}

static void
log_marks_xact_callback(XactEvent event, void *arg)
{
    switch (event)
    {
        case XACT_EVENT_COMMIT:
            if (deferred_log.set)
            {
                LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
                if (deferred_log.index > PgbCtl->log_index)
                    PgbCtl->log_index = deferred_log.index;
                if (deferred_log.synced > PgbCtl->log_synced)
                    PgbCtl->log_synced = deferred_log.synced;
                if (deferred_log.commit > PgbCtl->log_commit_index)
                    PgbCtl->log_commit_index = deferred_log.commit;
                LWLockRelease(PgbCtl->lock);
            }
            forget_log_marks();
            break;

        case XACT_EVENT_ABORT:
        case XACT_EVENT_PREPARE:
            /* A prepared transaction may commit where nothing publishes. */
            forget_log_marks();
            break;

        default:
            break;
    }
}

static void
log_marks_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                           SubTransactionId parentSubid, void *arg)
{
    int         level = GetCurrentTransactionNestLevel();

    if (!deferred_log.set || deferred_log.level < level)
        return;

    if (event == SUBXACT_EVENT_ABORT_SUB)
        forget_log_marks();
    else if (event == SUBXACT_EVENT_COMMIT_SUB)
        deferred_log.level = level - 1;
}

/* Publish these marks when the current transaction commits.  0 leaves one. */
static void
defer_log_marks(int64 idx, int64 synced, int64 committed)
{
    if (!log_callbacks_registered)
    {
        RegisterXactCallback(log_marks_xact_callback, NULL);
        RegisterSubXactCallback(log_marks_subxact_callback, NULL);
        log_callbacks_registered = true;
    }

    deferred_log.set = true;
    deferred_log.level = Max(deferred_log.level,
                             GetCurrentTransactionNestLevel());
    deferred_log.index = Max(deferred_log.index, idx);
    deferred_log.synced = Max(deferred_log.synced, synced);
    deferred_log.commit = Max(deferred_log.commit, committed);
}

/*
 * Store one entry, keeping whichever entry at that index has the higher
 * term.  Caller must be inside SPI.  Returns true if the entry landed.
 */
static bool
log_store(int64 log_index, int64 term, const char *data, bool committed)
{
    Oid         types[4] = {INT8OID, INT8OID, TEXTOID, BOOLOID};
    Datum       values[4];
    int         rc;

    values[0] = Int64GetDatum(log_index);
    values[1] = Int64GetDatum(term);
    values[2] = CStringGetTextDatum(data);
    values[3] = BoolGetDatum(committed);

    rc = SPI_execute_with_args(
        "INSERT INTO pgbully.log AS l (log_index, term, data, committed)"
        " VALUES ($1, $2, $3, $4)"
        " ON CONFLICT (log_index) DO UPDATE"
        "    SET term = excluded.term,"
        "        data = excluded.data,"
        "        committed = excluded.committed,"
        "        applied = (l.applied AND l.term = excluded.term),"
        "        created_at = CASE WHEN l.term = excluded.term"
        "                          THEN l.created_at ELSE now() END"
        "  WHERE excluded.term > l.term"
        "     OR (excluded.term = l.term AND excluded.committed AND NOT l.committed)",
        4, types, values, NULL, false, 0);

    if (rc != SPI_OK_INSERT)
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pgbully: could not store log entry " INT64_FORMAT,
                        log_index)));

    return SPI_processed > 0;
}

/* Mark every entry up to upto committed.  Caller must be inside SPI. */
static void
log_mark_committed(int64 upto)
{
    Oid         types[1] = {INT8OID};
    Datum       values[1];

    values[0] = Int64GetDatum(upto);
    SPI_execute_with_args("UPDATE pgbully.log SET committed = true"
                          " WHERE log_index <= $1 AND NOT committed",
                          1, types, values, NULL, false, 0);
}

/*
 * Which of two entries at the same index wins: a committed entry over one
 * that is not, since a majority holds it; otherwise the one written at the
 * higher term.
 */
static bool
log_entry_beats(int64 term_a, bool committed_a, int64 term_b, bool committed_b)
{
    if (committed_a != committed_b)
        return committed_a;
    return term_a > term_b;
}

/*
 * The entry this node holds at idx: false if none.  Caller must be inside
 * SPI.
 */
static bool
log_local_entry(int64 idx, int64 *term, bool *committed)
{
    Oid         types[1] = {INT8OID};
    Datum       args[1];
    int         rc;

    args[0] = Int64GetDatum(idx);
    rc = SPI_execute_with_args("SELECT term, committed FROM pgbully.log"
                               " WHERE log_index = $1",
                               1, types, args, NULL, false, 1);
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        bool        isnull;

        *term = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                            SPI_tuptable->tupdesc, 1, &isnull));
        *committed = DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0],
                                                SPI_tuptable->tupdesc, 2,
                                                &isnull));
        return true;
    }
    return false;
}

/*
 * Lower the shared marks to what the table now holds, after entries were
 * removed.  Only ever lowers: raising is left to the usual paths, which wait
 * for the transaction to commit where they have to.  Caller must be inside
 * SPI.
 */
static void
log_lower_marks(void)
{
    int64       last;
    int64       synced;

    last = spi_int64("SELECT coalesce(max(log_index), 0) FROM pgbully.log",
                     0, NULL, NULL);
    synced = contiguous_index();

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (last < PgbCtl->log_index)
        PgbCtl->log_index = last;
    if (synced < PgbCtl->log_synced)
        PgbCtl->log_synced = synced;
    LWLockRelease(PgbCtl->lock);

    if (last < deferred_log.index)
        deferred_log.index = last;
    if (synced < deferred_log.synced)
        deferred_log.synced = synced;
}

/*
 * Store an entry sent by the leader, which decides what the log holds.
 *
 * The entry is taken only if this node already holds the leader's entry
 * just before it, at prev_term (-1 skips the check), so that a node that
 * takes an entry holds the same log as the leader up to it: that is what
 * lets it mark entries committed by the leader's commit index, and what lets
 * the leader count it towards a majority.  Where this node holds a different
 * entry at the same index, the leader's replaces it, and everything after it
 * goes too: it belongs to a history the leader does not share.  A committed
 * entry is never given up for one that is not.
 *
 * Caller must be inside SPI.  Returns false if the entry was refused;
 * *truncated is set if entries were removed.
 */
static bool
log_store_from_leader(int64 idx, int64 term, const char *data,
                      bool committed, int64 prev_term, bool *truncated)
{
    int64       have_term;
    bool        have_committed;

    *truncated = false;

    if (prev_term >= 0 && idx > 1)
    {
        int64       t;
        bool        c;

        if (!log_local_entry(idx - 1, &t, &c) || t != prev_term)
            return false;
    }

    if (log_local_entry(idx, &have_term, &have_committed) &&
        have_term != term)
    {
        Oid         types[1] = {INT8OID};
        Datum       args[1];

        if (have_committed && !committed)
        {
            ereport(LOG,
                    (errmsg("pgbully: keeping committed log entry " INT64_FORMAT
                            " of term " INT64_FORMAT ", not replacing it with "
                            "an uncommitted entry of term " INT64_FORMAT,
                            idx, have_term, term)));
            return false;
        }

        args[0] = Int64GetDatum(idx);
        SPI_execute_with_args("DELETE FROM pgbully.log WHERE log_index >= $1",
                              1, types, args, NULL, false, 0);
        ereport(LOG,
                (errmsg("pgbully: replaced log entry " INT64_FORMAT " of term "
                        INT64_FORMAT " and every entry after it with the "
                        "leader's entry of term " INT64_FORMAT,
                        idx, have_term, term),
                 errdetail("The replaced entries were written on the losing "
                           "side of a partition, or by a deposed leader.")));
        *truncated = true;
    }

    (void) log_store(idx, term, data, committed);
    return true;
}

/* Members of the cluster, this node included. */
static int
cluster_size(void)
{
    int         n = 0;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    for (i = 0; i < PgbCtl->npeers; i++)
        if (PgbCtl->peers[i].in_use)
            n++;
    LWLockRelease(PgbCtl->lock);

    return n > 0 ? n : 1;
}

/*
 * Copy out the peer list.  *self is set to this node's own entry, which the
 * leader uses to store its entries in transactions of their own.  Returns the
 * number of peers copied.
 */
static int
copy_peers(PgbPeer *peers, PgbPeer *self, bool *have_self, int64 *term)
{
    int         npeers;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    npeers = PgbCtl->npeers;
    memcpy(peers, PgbCtl->peers, sizeof(PgbPeer) * npeers);
    *have_self = false;
    for (i = 0; i < npeers; i++)
    {
        if (peers[i].in_use && peers[i].node_id == PgbCtl->my_node_id)
        {
            *self = peers[i];
            *have_self = true;
        }
    }
    *term = PgbCtl->term;
    LWLockRelease(PgbCtl->lock);

    return npeers;
}

/*
 * Store an entry on this node in a transaction of its own, through the same
 * rpc_log_apply() the peers run.  Returns false if this node refused it (see
 * log_store_from_leader()); raises if it cannot reach itself.
 */
static bool
store_on_self(const PgbPeer *self, int64 idx, int64 entry_term,
              const char *data, int64 commit_index, int64 term,
              int64 prev_term)
{
    PgbRpcResult rc;

    rc = pgbully_send_log_apply(self, idx, entry_term, data, commit_index,
                                term, prev_term);
    if (rc == PGB_RPC_DECLINED)
        return false;
    if (rc != PGB_RPC_OK)
        ereport(ERROR,
                (errcode(ERRCODE_CONNECTION_FAILURE),
                 errmsg("pgbully: could not store log entry " INT64_FORMAT
                        " on this node", idx),
                 errdetail("The leader stores its own entries over a loopback "
                           "connection to its pgbully.nodes address, "
                           "\"%s\".", self->conninfo)));
    return true;
}

/*
 * Has this node, as leader in term, already pulled from node_id?
 */
static bool
log_peer_synced(int32 node_id, int64 term)
{
    bool        done = false;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    if (PgbCtl->log_synced_term == term)
    {
        for (i = 0; i < PgbCtl->log_nsynced_peers; i++)
            if (PgbCtl->log_synced_peers[i] == node_id)
                done = true;
    }
    LWLockRelease(PgbCtl->lock);

    return done;
}

static void
log_note_peer_synced(int32 node_id, int64 term)
{
    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (PgbCtl->log_synced_term != term)
    {
        PgbCtl->log_synced_term = term;
        PgbCtl->log_nsynced_peers = 0;
    }
    if (PgbCtl->log_nsynced_peers < PGBULLY_MAX_NODES)
        PgbCtl->log_synced_peers[PgbCtl->log_nsynced_peers++] = node_id;
    LWLockRelease(PgbCtl->lock);
}

/* Index of the row for log index idx in a fetched result, or -1. */
static int
row_for_index(PGresult *res, int64 idx)
{
    int         n = PQntuples(res);
    int         r;

    for (r = 0; r < n; r++)
        if (strtoll(PQgetvalue(res, r, 0), NULL, 10) == idx)
            return r;
    return -1;
}

/*
 * As leader, take from one peer the entries that should replace or extend
 * this node's own.  Caller holds the append lock.  Returns false if the peer
 * could not be reached.
 *
 * Both logs are read from this node's commit index on: everything up to it
 * is held by a majority, and so by every log that could win.  Walking up
 * from there, the first index where the two differ decides: if the peer's
 * entry wins there (log_entry_beats()), the peer's entries from that index
 * on replace this node's; if this node's wins, the rest of the peer's log is
 * a losing history and is ignored.  Where this node has no entry, the
 * peer's fills the gap.  This node's own log is read through the loopback
 * connection, so the caller's snapshot does not matter.
 */
static bool
log_sync_from_peer(const PgbPeer *self, const PgbPeer *peer, int64 term)
{
    void       *raw = NULL;
    PGresult   *theirs;
    PGresult   *ours;
    int64       base;
    int64       prev_term = 0;
    int64       idx;
    bool        diverged = false;
    int         taken = 0;
    int         n;
    int         r;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    base = PgbCtl->log_commit_index;
    LWLockRelease(PgbCtl->lock);

    /* From base - 1, so that both answers start with the entry at base. */
    if (pgbully_fetch_log_since(peer, base > 0 ? base - 1 : 0, &raw) != PGB_RPC_OK)
        return false;
    theirs = (PGresult *) raw;

    if (pgbully_fetch_log_since(self, base > 0 ? base - 1 : 0, &raw) != PGB_RPC_OK)
    {
        PQclear(theirs);
        ereport(ERROR,
                (errcode(ERRCODE_CONNECTION_FAILURE),
                 errmsg("pgbully: could not read this node's log"),
                 errdetail("The leader reads its own log over a loopback "
                           "connection to its pgbully.nodes address, "
                           "\"%s\".", self->conninfo)));
    }
    ours = (PGresult *) raw;

    if (base > 0)
    {
        int         t = row_for_index(theirs, base);
        int         o = row_for_index(ours, base);

        /*
         * A peer that does not hold our committed entry at base is behind;
         * one that holds a different one has nothing we could take safely.
         */
        if (t < 0 || o < 0 ||
            strcmp(PQgetvalue(theirs, t, 1), PQgetvalue(ours, o, 1)) != 0)
        {
            PQclear(theirs);
            PQclear(ours);
            return true;
        }
        prev_term = strtoll(PQgetvalue(ours, o, 1), NULL, 10);
    }

    n = PQntuples(theirs);
    idx = base + 1;
    for (r = 0; r < n; r++)
    {
        int64       pidx = strtoll(PQgetvalue(theirs, r, 0), NULL, 10);
        int64       pterm = strtoll(PQgetvalue(theirs, r, 1), NULL, 10);
        bool        pcomm = (PQgetvalue(theirs, r, 3)[0] == 't');
        int         o;

        if (pidx < idx)
            continue;
        if (pidx != idx)
            break;              /* a hole in the peer's log */

        CHECK_FOR_INTERRUPTS();

        o = diverged ? -1 : row_for_index(ours, idx);
        if (o >= 0)
        {
            int64       oterm = strtoll(PQgetvalue(ours, o, 1), NULL, 10);
            bool        ocomm = (PQgetvalue(ours, o, 3)[0] == 't');

            if (oterm == pterm)
            {
                prev_term = pterm;
                idx++;
                continue;
            }
            if (!log_entry_beats(pterm, pcomm, oterm, ocomm))
                break;          /* ours wins; the rest of theirs loses */
        }

        if (!store_on_self(self, idx, pterm, PQgetvalue(theirs, r, 2),
                           pcomm ? idx : 0, term, prev_term))
            break;
        /* Storing over a different entry dropped everything after it. */
        if (o >= 0)
            diverged = true;
        taken++;
        prev_term = pterm;
        idx++;
    }

    PQclear(theirs);
    PQclear(ours);

    if (taken > 0)
        ereport(LOG,
                (errmsg("pgbully: took %d log entr%s from node %d in term "
                        INT64_FORMAT,
                        taken, taken == 1 ? "y" : "ies", peer->node_id, term)));
    return true;
}

/*
 * As leader, pull from every reachable peer not yet pulled from in this
 * term.  Caller holds the append lock.  synced[i] is set for each peer that
 * has been pulled from in this term, now or earlier.
 */
static void
log_leader_sync(const PgbPeer *self, PgbPeer *peers, int npeers, int64 term,
                bool *synced)
{
    int         i;

    for (i = 0; i < npeers; i++)
    {
        synced[i] = false;
        if (!peers[i].in_use || peers[i].node_id == self->node_id)
            continue;

        CHECK_FOR_INTERRUPTS();

        if (log_peer_synced(peers[i].node_id, term))
            synced[i] = true;
        else if (log_sync_from_peer(self, &peers[i], term))
        {
            log_note_peer_synced(peers[i].node_id, term);
            synced[i] = true;
        }
    }
}

/* The term of this node's entry at idx, read over the loopback; 0 if none. */
static int64
self_entry_term(const PgbPeer *self, int64 idx)
{
    void       *raw = NULL;
    PGresult   *res;
    int64       t = 0;
    int         r;

    if (idx <= 0)
        return 0;
    if (pgbully_fetch_log_since(self, idx - 1, &raw) != PGB_RPC_OK)
        ereport(ERROR,
                (errcode(ERRCODE_CONNECTION_FAILURE),
                 errmsg("pgbully: could not read this node's log"),
                 errdetail("The leader reads its own log over a loopback "
                           "connection to its pgbully.nodes address, "
                           "\"%s\".", self->conninfo)));
    res = (PGresult *) raw;
    r = row_for_index(res, idx);
    if (r >= 0)
        t = strtoll(PQgetvalue(res, r, 1), NULL, 10);
    PQclear(res);
    return t;
}

/*
 * As leader, bring a peer that refused an entry up to this node's log, up to
 * upto: the peer lacked the entry before it, or held a different one.  Both
 * logs are read from this node's commit index on (from the start, if the
 * peer does not hold even that), and this node's entries are sent from the
 * first index where the two differ.  Returns true if the peer took them all.
 */
static bool
log_repair_peer(const PgbPeer *self, const PgbPeer *peer, int64 upto,
                int64 commit_index, int64 term)
{
    int64       from;
    int         attempt;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    from = PgbCtl->log_commit_index;
    LWLockRelease(PgbCtl->lock);
    from = from > 0 ? from - 1 : 0;

    for (attempt = 0; attempt < 2; attempt++)
    {
        void       *raw = NULL;
        PGresult   *theirs;
        PGresult   *ours;
        int64       prev_term = 0;
        int64       i;
        bool        ok = true;

        if (pgbully_fetch_log_since(peer, from, &raw) != PGB_RPC_OK)
            return false;
        theirs = (PGresult *) raw;
        if (pgbully_fetch_log_since(self, from, &raw) != PGB_RPC_OK)
        {
            PQclear(theirs);
            return false;
        }
        ours = (PGresult *) raw;

        /* Everything up to from has to match already, or start again at 0. */
        if (from > 0)
        {
            int         t = row_for_index(theirs, from);
            int         o = row_for_index(ours, from);

            if (t < 0 || o < 0 ||
                strcmp(PQgetvalue(theirs, t, 1), PQgetvalue(ours, o, 1)) != 0)
            {
                PQclear(theirs);
                PQclear(ours);
                from = 0;
                continue;
            }
            prev_term = strtoll(PQgetvalue(ours, o, 1), NULL, 10);
        }

        for (i = from + 1; i <= upto && ok; i++)
        {
            int         o = row_for_index(ours, i);
            int         t = row_for_index(theirs, i);
            int64       oterm;

            if (o < 0)
            {
                ok = false;     /* our own log has a hole: give up */
                break;
            }
            oterm = strtoll(PQgetvalue(ours, o, 1), NULL, 10);

            if (t < 0 || strtoll(PQgetvalue(theirs, t, 1), NULL, 10) != oterm)
            {
                CHECK_FOR_INTERRUPTS();
                ok = (pgbully_send_log_apply(peer, i, oterm,
                                             PQgetvalue(ours, o, 2),
                                             commit_index, term,
                                             prev_term) == PGB_RPC_OK);
                /* Taking a different entry dropped the rest of theirs. */
                if (ok && t >= 0)
                {
                    PQclear(theirs);
                    theirs = PQmakeEmptyPGresult(NULL, PGRES_TUPLES_OK);
                }
            }
            prev_term = oterm;
        }

        PQclear(theirs);
        PQclear(ours);
        return ok;
    }
    return false;
}

/* Take the append lock, a session-level lock released by hand. */
static void
log_lock_appends(LOCKTAG *tag)
{
    SET_LOCKTAG_ADVISORY(*tag, MyDatabaseId, LOG_LOCK_KEY1, LOG_LOCK_KEY2, 2);
    (void) LockAcquire(tag, ExclusiveLock, true, false);
}

/*
 * Append an entry on the leader and replicate it.  Returns whether a
 * majority holds it, in which case it is committed.
 *
 * Only an entry of the current term is committed by counting the peers that
 * hold it, as in Raft: a peer that takes an entry holds the leader's log up
 * to it (see log_store_from_leader()), so a majority holding a current-term
 * entry holds everything before it too, and no later leader can win with a
 * log that lacks it.  An entry log_append() writes under an older term is
 * committed by the next current-term entry after it.
 */
static bool
append_entry(int64 entry_term, const char *data)
{
    PgbPeer     peers[PGBULLY_MAX_NODES];
    PgbPeer     self;
    bool        have_self;
    int         npeers;
    int64       term;
    LOCKTAG     tag;
    volatile bool committed = false;

    npeers = copy_peers(peers, &self, &have_self, &term);
    if (!have_self)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("cannot append to the log: this node is not in pgbully.nodes"),
                 errhint("The leader stores its own entries through its own "
                         "pgbully.nodes address.")));

    SPI_connect();
    log_ensure_seeded();
    SPI_finish();

    /*
     * A session-level lock, so it is released here and not held until the
     * caller commits; an error has to release it by hand.
     */
    log_lock_appends(&tag);

    PG_TRY();
    {
        bool        synced[PGBULLY_MAX_NODES];
        int64       idx;
        int64       prev_term;
        int64       commit_index;
        int         acked = 0;
        int         i;

        log_leader_sync(&self, peers, npeers, term, synced);

        LWLockAcquire(PgbCtl->lock, LW_SHARED);
        idx = PgbCtl->log_index + 1;
        commit_index = PgbCtl->log_commit_index;
        LWLockRelease(PgbCtl->lock);

        prev_term = self_entry_term(&self, idx - 1);
        if (!store_on_self(&self, idx, entry_term, data, commit_index, term,
                           prev_term))
            ereport(ERROR,
                    (errcode(ERRCODE_INTERNAL_ERROR),
                     errmsg("pgbully: could not append log entry " INT64_FORMAT,
                            idx)));

        /*
         * A peer that could not be pulled from in this term is not pushed
         * to: it was unreachable a moment ago, and its log has not been
         * checked for entries that should win over ours.
         */
        for (i = 0; i < npeers; i++)
        {
            PgbRpcResult rc;

            if (!synced[i])
                continue;

            CHECK_FOR_INTERRUPTS();

            rc = pgbully_send_log_apply(&peers[i], idx, entry_term, data,
                                        commit_index, term, prev_term);
            if (rc == PGB_RPC_DECLINED &&
                log_repair_peer(&self, &peers[i], idx, commit_index, term))
                rc = PGB_RPC_OK;
            if (rc == PGB_RPC_OK)
                acked++;
        }

        if (entry_term == term && acked + 1 >= cluster_size() / 2 + 1)
        {
            /* Mark it committed here too, again in its own transaction. */
            (void) store_on_self(&self, idx, entry_term, data, idx, term,
                                 prev_term);

            /*
             * Tell the peers it is committed, so their copies say so without
             * waiting for the next entry or a catch-up.  Best effort, like
             * the push itself.
             */
            for (i = 0; i < npeers; i++)
            {
                if (!synced[i])
                    continue;
                CHECK_FOR_INTERRUPTS();
                (void) pgbully_send_log_apply(&peers[i], idx, entry_term, data,
                                              idx, term, prev_term);
            }

            LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
            PgbCtl->log_replicated++;
            LWLockRelease(PgbCtl->lock);
            committed = true;
        }
    }
    PG_CATCH();
    {
        LockRelease(&tag, ExclusiveLock, true);
        PG_RE_THROW();
    }
    PG_END_TRY();

    LockRelease(&tag, ExclusiveLock, true);

    return committed;
}

/*
 * As leader, pull from the peers now, without appending: what the first
 * append in a term would do.  Returns false if this node cannot reach
 * itself.
 */
static bool
log_leader_sync_now(void)
{
    PgbPeer     peers[PGBULLY_MAX_NODES];
    PgbPeer     self;
    bool        have_self;
    bool        synced[PGBULLY_MAX_NODES];
    int         npeers;
    int64       term;
    LOCKTAG     tag;

    npeers = copy_peers(peers, &self, &have_self, &term);
    if (!have_self)
        return false;

    SPI_connect();
    log_ensure_seeded();
    SPI_finish();

    log_lock_appends(&tag);
    PG_TRY();
    {
        log_leader_sync(&self, peers, npeers, term, synced);
    }
    PG_CATCH();
    {
        LockRelease(&tag, ExclusiveLock, true);
        PG_RE_THROW();
    }
    PG_END_TRY();
    LockRelease(&tag, ExclusiveLock, true);

    return true;
}

/* True if the current role may write pgbully.log; see may_write_store(). */
static bool
may_write_log(void)
{
    Oid         rel = get_relname_relid("log", get_namespace_oid("pgbully", true));

    if (!OidIsValid(rel))
        return false;
    return pg_class_aclcheck(rel, GetUserId(),
                             ACL_INSERT | ACL_UPDATE | ACL_DELETE) == ACLCHECK_OK;
}

/*
 * Pull whatever this follower is missing from the leader, and the commit
 * state of what it already holds.  Caller must be inside SPI.  Returns true
 * if it now holds every entry the leader had advertised.  An index
 * advertised by an earlier leader, or in an earlier term, is not counted.
 */
static bool
log_catch_up(void)
{
    PgbPeer     leader_peer;
    int32       leader_id;
    int64       from;
    int64       advertised;
    bool        found = false;
    void       *raw = NULL;
    PGresult   *res;
    int64       highest = 0;
    int64       committed = 0;
    int64       synced;
    int64       prev_term;
    int64       our_term;
    bool        complete = true;
    bool        truncated = false;
    int         n;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    leader_id = PgbCtl->leader_id;
    from = Min(Max(PgbCtl->log_synced, deferred_log.synced),
               Max(PgbCtl->log_commit_index, deferred_log.commit));
    advertised = pgbully_advertised_current() ? PgbCtl->leader_log_index : 0;
    if (leader_id != PGBULLY_NO_LEADER && leader_id != PgbCtl->my_node_id)
    {
        for (i = 0; i < PgbCtl->npeers; i++)
        {
            if (PgbCtl->peers[i].in_use &&
                PgbCtl->peers[i].node_id == leader_id)
            {
                leader_peer = PgbCtl->peers[i];
                found = true;
                break;
            }
        }
    }
    LWLockRelease(PgbCtl->lock);

    if (!found)
        return false;

    /*
     * Ask from the entry at from on, to check that this node holds the
     * leader's entry there: then everything up to it matches, and the rest
     * can be taken in order.  If it does not, the logs part earlier, and the
     * whole of the leader's log is fetched instead.
     */
    for (;;)
    {
        int64       t;
        bool        c;

        if (pgbully_fetch_log_since(&leader_peer, from > 0 ? from - 1 : 0,
                                    &raw) != PGB_RPC_OK)
            return false;
        res = (PGresult *) raw;
        if (from == 0)
            break;
        if (PQntuples(res) > 0 &&
            strtoll(PQgetvalue(res, 0, 0), NULL, 10) == from &&
            log_local_entry(from, &t, &c) &&
            t == strtoll(PQgetvalue(res, 0, 1), NULL, 10))
            break;
        PQclear(res);
        from = 0;
    }

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    our_term = PgbCtl->term;
    LWLockRelease(PgbCtl->lock);

    n = PQntuples(res);
    prev_term = (from > 0) ? strtoll(PQgetvalue(res, 0, 1), NULL, 10) : 0;
    highest = from;
    for (i = 0; i < n; i++)
    {
        int64       idx = strtoll(PQgetvalue(res, i, 0), NULL, 10);
        int64       term = strtoll(PQgetvalue(res, i, 1), NULL, 10);
        bool        comm = (PQgetvalue(res, i, 3)[0] == 't');
        bool        cut;

        if (idx <= from)
            continue;
        if (idx != highest + 1 ||
            !log_store_from_leader(idx, term, PQgetvalue(res, i, 2), comm,
                                   prev_term, &cut))
        {
            complete = false;
            break;
        }
        truncated |= cut;
        prev_term = term;
        highest = idx;
        if (comm)
            committed = idx;
    }
    PQclear(res);

    /*
     * Entries past the leader's last one, from an earlier term and not
     * committed, belong to a history the leader does not share: a deposed
     * leader's own appends, say.  Entries of the current term came from
     * this leader after it answered, and stay.
     */
    if (complete)
    {
        Oid         types[2] = {INT8OID, INT8OID};
        Datum       args[2];

        args[0] = Int64GetDatum(highest);
        args[1] = Int64GetDatum(our_term);
        SPI_execute_with_args("DELETE FROM pgbully.log"
                              " WHERE log_index > $1 AND term < $2"
                              "   AND NOT committed",
                              2, types, args, NULL, false, 0);
        if (SPI_processed > 0)
        {
            ereport(LOG,
                    (errmsg("pgbully: dropped " UINT64_FORMAT " log entr%s "
                            "past the leader's last entry " INT64_FORMAT,
                            (uint64) SPI_processed,
                            SPI_processed == 1 ? "y" : "ies", highest),
                     errdetail("They were written on the losing side of a "
                               "partition, or by a deposed leader.")));
            truncated = true;
        }

        LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
        PgbCtl->log_verified_term = our_term;
        LWLockRelease(PgbCtl->lock);
    }

    if (truncated)
        log_lower_marks();

    if (committed > 0)
        log_mark_committed(committed);

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    PgbCtl->repl_received += n;
    LWLockRelease(PgbCtl->lock);

    /*
     * The leader's log has no holes, so this node now holds every entry up
     * to the highest one fetched.  The entries are part of the caller's
     * transaction, so the marks wait for it to commit.
     */
    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    synced = Max(PgbCtl->log_synced, deferred_log.synced);
    LWLockRelease(PgbCtl->lock);
    if (highest > synced)
        synced = highest;
    defer_log_marks(highest, synced, committed);

    return synced >= advertised;
}

/*
 * Before a read on a follower: catch up if behind, unless the transaction is
 * read-only or the role may not write the log, in which case answer from the
 * local copy.
 */
static void
log_freshen(void)
{
    bool        behind;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    behind = (PgbCtl->state != PGB_LEADER &&
              pgbully_advertised_current() &&
              (PgbCtl->leader_log_index > Max(PgbCtl->log_synced,
                                              deferred_log.synced) ||
               PgbCtl->log_verified_term != PgbCtl->term));
    LWLockRelease(PgbCtl->lock);

    /*
     * Once per term a follower checks its log against the new leader's even
     * when it does not look behind: after a partition it may hold entries
     * the leader does not, at indexes the leader has reached.
     *
     * In a transaction of its own where it can; see freshen() in kv.c.
     */
    if (behind && !XactReadOnly && may_write_log() &&
        !pgbully_catch_up_on_self(true))
        log_catch_up();
}

/* -------------------------------------------------------------------------
 * Appends -- leader only
 * ------------------------------------------------------------------------- */

/*
 * replicate_entry(entry_data) -> boolean
 *
 * Append an entry in the current term.  true once a majority holds it and it
 * is committed; NULL if it was stored and sent but a majority did not
 * confirm it, in which case it may still be committed later.
 */
Datum
pgbully_replicate_entry(PG_FUNCTION_ARGS)
{
    char       *data;
    int64       term;
    volatile bool committed = false;
    int64       cmd;
    MemoryContext caller_cxt = CurrentMemoryContext;

    require_shmem();
    require_leader("replicate an entry");

    data = text_to_cstring(PG_GETARG_TEXT_PP(0));

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    term = PgbCtl->term;
    LWLockRelease(PgbCtl->lock);

    cmd = pgbully_command_begin(PGB_CMD_LOG_APPEND, 0, NULL);
    PG_TRY();
    {
        committed = append_entry(term, data);
    }
    PG_CATCH();
    {
        pgbully_command_fail_from_error(cmd, caller_cxt);
        PG_RE_THROW();
    }
    PG_END_TRY();

    if (!committed)
    {
        pgbully_command_finish(cmd, PGB_CMD_PROPOSED,
                               "a majority did not confirm the entry");
        PG_RETURN_NULL();
    }

    pgbully_command_finish(cmd, PGB_CMD_APPLIED, NULL);
    PG_RETURN_BOOL(true);
}

/*
 * log_append(term, data) -> boolean
 *
 * Append an entry recorded under the given term.  The term may be older than
 * the current one, but not newer, and not older than the last entry's: a log
 * never goes back in time.  false, counted as an error, if it is refused;
 * true once the entry is stored and sent.
 */
Datum
pgbully_log_append(PG_FUNCTION_ARGS)
{
    int64       entry_term = PG_GETARG_INT64(0);
    char       *data;
    int64       current;
    int64       last_term;
    int64       cmd;
    MemoryContext caller_cxt = CurrentMemoryContext;

    require_shmem();
    require_leader("append to the log");

    data = text_to_cstring(PG_GETARG_TEXT_PP(1));

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    current = PgbCtl->term;
    LWLockRelease(PgbCtl->lock);

    cmd = pgbully_command_begin(PGB_CMD_LOG_APPEND, 0, NULL);

    SPI_connect();
    last_term = spi_int64("SELECT coalesce((SELECT term FROM pgbully.log"
                          " ORDER BY log_index DESC LIMIT 1), 0)",
                          0, NULL, NULL);
    SPI_finish();

    if (entry_term <= 0 || entry_term > current || entry_term < last_term)
    {
        char        reason[PGBULLY_CMD_ERROR_LEN];

        snprintf(reason, sizeof(reason),
                 "term " INT64_FORMAT " is outside " INT64_FORMAT ".."
                 INT64_FORMAT, entry_term,
                 last_term > 0 ? last_term : 1, current);
        pgbully_command_finish(cmd, PGB_CMD_FAILED, reason);
        count_error();
        PG_RETURN_BOOL(false);
    }

    PG_TRY();
    {
        (void) append_entry(entry_term, data);
    }
    PG_CATCH();
    {
        pgbully_command_fail_from_error(cmd, caller_cxt);
        PG_RE_THROW();
    }
    PG_END_TRY();

    pgbully_command_finish(cmd, PGB_CMD_APPLIED, NULL);
    PG_RETURN_BOOL(true);
}

/* -------------------------------------------------------------------------
 * Commit and apply -- this node's bookkeeping
 * ------------------------------------------------------------------------- */

/*
 * log_commit(index) -> boolean
 *
 * Mark every entry up to index committed on this node.  false, counted as an
 * error, if this node holds no entry at index.
 */
Datum
pgbully_log_commit(PG_FUNCTION_ARGS)
{
    int64       idx = PG_GETARG_INT64(0);
    Oid         types[1] = {INT8OID};
    Datum       args[1];
    bool        present;
    int64       cmd;

    require_shmem();

    cmd = pgbully_command_begin(PGB_CMD_LOG_COMMIT, 0, NULL);
    args[0] = Int64GetDatum(idx);

    SPI_connect();
    log_ensure_seeded();
    present = spi_int64("SELECT count(*) FROM pgbully.log WHERE log_index = $1",
                        1, types, args) == 1;
    if (present)
        log_mark_committed(idx);
    SPI_finish();

    if (!present)
    {
        pgbully_command_finish(cmd, PGB_CMD_FAILED, "no entry at that index");
        count_error();
        PG_RETURN_BOOL(false);
    }

    note_log(0, idx, false);
    pgbully_command_finish(cmd, PGB_CMD_APPLIED, NULL);
    PG_RETURN_BOOL(true);
}

/* Set the persisted applied index.  Caller must be inside SPI. */
static void
store_applied_index(int64 idx, bool only_forward)
{
    Oid         types[1] = {INT8OID};
    Datum       args[1];

    args[0] = Int64GetDatum(idx);

    if (only_forward)
        SPI_execute_with_args(
            "INSERT INTO pgbully.log_state AS s (applied_index) VALUES ($1)"
            " ON CONFLICT (id) DO UPDATE"
            "    SET applied_index = greatest(s.applied_index, excluded.applied_index)",
            1, types, args, NULL, false, 0);
    else
        SPI_execute_with_args(
            "INSERT INTO pgbully.log_state (applied_index) VALUES ($1)"
            " ON CONFLICT (id) DO UPDATE SET applied_index = excluded.applied_index",
            1, types, args, NULL, false, 0);

    SPI_execute_with_args("UPDATE pgbully.log SET applied = (log_index <= $1)"
                          " WHERE applied <> (log_index <= $1 AND committed)",
                          1, types, args, NULL, false, 0);
}

/*
 * log_apply(index) -> boolean
 *
 * Record that the application has applied every committed entry up to
 * index.  false, counted as an error, if the entry at index is absent or not
 * yet committed: an uncommitted entry may still be replaced.
 */
Datum
pgbully_log_apply(PG_FUNCTION_ARGS)
{
    int64       idx = PG_GETARG_INT64(0);
    Oid         types[1] = {INT8OID};
    Datum       args[1];
    bool        ready;
    int64       cmd;

    require_shmem();

    cmd = pgbully_command_begin(PGB_CMD_LOG_APPLY, 0, NULL);
    args[0] = Int64GetDatum(idx);

    SPI_connect();
    ready = spi_int64("SELECT count(*) FROM pgbully.log"
                      " WHERE log_index = $1 AND committed",
                      1, types, args) == 1;
    if (ready)
        store_applied_index(idx, true);
    SPI_finish();

    if (!ready)
    {
        pgbully_command_finish(cmd, PGB_CMD_FAILED,
                               "no committed entry at that index");
        count_error();
        PG_RETURN_BOOL(false);
    }

    pgbully_command_finish(cmd, PGB_CMD_APPLIED, NULL);
    PG_RETURN_BOOL(true);
}

/* get_applied_index() -> bigint : 0 until something is recorded */
Datum
pgbully_get_applied_index(PG_FUNCTION_ARGS)
{
    int64       v;

    require_shmem();

    SPI_connect();
    v = spi_int64("SELECT coalesce((SELECT applied_index FROM pgbully.log_state), 0)",
                  0, NULL, NULL);
    SPI_finish();

    PG_RETURN_INT64(v);
}

/*
 * record_applied_index(index) -> void
 *
 * Set the applied index outright -- for an application that tracks its own
 * position and wants it persisted -- and mark the committed entries up to it
 * applied.
 */
Datum
pgbully_record_applied_index(PG_FUNCTION_ARGS)
{
    int64       idx = PG_GETARG_INT64(0);

    require_shmem();

    if (idx < 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("applied index must not be negative")));

    SPI_connect();
    store_applied_index(idx, false);
    SPI_finish();

    PG_RETURN_VOID();
}

/* -------------------------------------------------------------------------
 * Reads -- any node
 * ------------------------------------------------------------------------- */

/* log_get_entry(index) -> text, NULL if this node holds no such entry */
Datum
pgbully_log_get_entry(PG_FUNCTION_ARGS)
{
    Oid         types[1] = {INT8OID};
    Datum       args[1];
    char       *result = NULL;
    MemoryContext caller_cxt = CurrentMemoryContext;
    int         rc;

    require_shmem();

    args[0] = PG_GETARG_DATUM(0);

    SPI_connect();
    log_ensure_seeded();
    log_freshen();

    /* read_only = false, so the read sees what log_freshen() just stored. */
    rc = SPI_execute_with_args("SELECT data FROM pgbully.log WHERE log_index = $1",
                               1, types, args, NULL, false, 1);
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        bool        isnull;
        Datum       d = SPI_getbinval(SPI_tuptable->vals[0],
                                      SPI_tuptable->tupdesc, 1, &isnull);

        /* Copy out of SPI memory, which SPI_finish() frees. */
        if (!isnull)
        {
            MemoryContext spi_cxt = MemoryContextSwitchTo(caller_cxt);

            result = text_to_cstring(DatumGetTextPP(d));
            MemoryContextSwitchTo(spi_cxt);
        }
    }
    SPI_finish();

    if (result == NULL)
        PG_RETURN_NULL();
    PG_RETURN_TEXT_P(cstring_to_text(result));
}

/*
 * log_get_stats() / log_get_replication_status() -> one row, as a set.
 *
 *   log_size      entries held on this node
 *   last_index    highest index held
 *   commit_index  highest index held and committed
 *   last_applied  the recorded applied index
 *   replicated    entries this node, as leader, got a majority to hold
 *   committed     entries held and committed
 *   applied       entries held and applied
 *   errors        refused appends, commits and applies
 */
Datum
pgbully_log_get_stats(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    Datum       values[8];
    bool        nulls[8];
    int64       stats[6] = {0, 0, 0, 0, 0, 0};
    int64       replicated;
    int64       errors;
    int         rc;
    int         c;

    require_shmem();

    InitMaterializedSRF(fcinfo, 0);

    SPI_connect();
    log_ensure_seeded();
    log_freshen();

    rc = SPI_execute(
        "SELECT count(*),"
        "       coalesce(max(log_index), 0),"
        "       coalesce(max(log_index) FILTER (WHERE committed), 0),"
        "       coalesce((SELECT applied_index FROM pgbully.log_state), 0),"
        "       count(*) FILTER (WHERE committed),"
        "       count(*) FILTER (WHERE applied)"
        " FROM pgbully.log", false, 1);
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        for (c = 0; c < 6; c++)
        {
            bool        isnull;
            Datum       d = SPI_getbinval(SPI_tuptable->vals[0],
                                          SPI_tuptable->tupdesc, c + 1, &isnull);

            stats[c] = isnull ? 0 : DatumGetInt64(d);
        }
    }
    SPI_finish();

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    replicated = PgbCtl->log_replicated;
    errors = PgbCtl->log_errors;
    LWLockRelease(PgbCtl->lock);

    memset(nulls, 0, sizeof(nulls));
    values[0] = Int64GetDatum(stats[0]);
    values[1] = Int64GetDatum(stats[1]);
    values[2] = Int64GetDatum(stats[2]);
    values[3] = Int64GetDatum(stats[3]);
    values[4] = Int64GetDatum(replicated);
    values[5] = Int64GetDatum(stats[4]);
    values[6] = Int64GetDatum(stats[5]);
    values[7] = Int64GetDatum(errors);

    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);

    return (Datum) 0;
}

/*
 * log_sync_with_leader() -> boolean
 *
 * Pull from the leader now, without waiting for a heartbeat.  true if this
 * node then holds every entry the leader has advertised, or is itself the
 * leader; false if no leader is reachable or this node is still behind.
 */
Datum
pgbully_log_sync_with_leader(PG_FUNCTION_ARGS)
{
    bool        caught_up;

    require_shmem();

    /* On the leader: pull from the peers, as the next append would. */
    if (am_leader())
        PG_RETURN_BOOL(log_leader_sync_now());

    SPI_connect();
    log_ensure_seeded();
    caught_up = log_catch_up();
    SPI_finish();

    PG_RETURN_BOOL(caught_up);
}

/* -------------------------------------------------------------------------
 * Inbound replication
 * ------------------------------------------------------------------------- */

/*
 * rpc_log_apply(log_index, term, data, commit_index, leader_term,
 *               sender_id, prev_term) -> bigint
 *
 * One entry from the leader -- or from this node itself, when it is the
 * leader storing its own entry.  Refused, returning NULL, if the sender's
 * term is older than ours or the sender is not a member, and, unless
 * prev_term is -1, if this node does not hold the sender's entry before it
 * or would have to give up a committed entry for it; see
 * log_store_from_leader().  Entries up to the leader's commit index are
 * marked committed.  Returns the highest index this node holds afterwards.
 */
Datum
pgbully_rpc_log_apply(PG_FUNCTION_ARGS)
{
    int64       idx = PG_GETARG_INT64(0);
    int64       entry_term = PG_GETARG_INT64(1);
    char       *data = text_to_cstring(PG_GETARG_TEXT_PP(2));
    int64       commit_index = PG_GETARG_INT64(3);
    int64       leader_term = PG_GETARG_INT64(4);
    int32       sender_id = (PG_NARGS() > 5) ? PG_GETARG_INT32(5) : 0;
    int64       prev_term = (PG_NARGS() > 6) ? PG_GETARG_INT64(6) : -1;
    int64       our_term;
    int64       now_at;
    int64       committed;
    bool        truncated = false;

    require_shmem();

    if (idx <= 0)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("log index must be positive")));

    if (pgbully_sender_refused(sender_id, "a log entry"))
    {
        LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
        PgbCtl->repl_received++;
        PgbCtl->repl_rejected++;
        LWLockRelease(PgbCtl->lock);
        PG_RETURN_NULL();
    }

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    our_term = PgbCtl->term;
    PgbCtl->repl_received++;
    if (leader_term < our_term)
        PgbCtl->repl_rejected++;
    LWLockRelease(PgbCtl->lock);

    if (leader_term < our_term)
        PG_RETURN_NULL();

    SPI_connect();
    log_ensure_seeded();
    if (prev_term < 0)
        log_store(idx, entry_term, data, idx <= commit_index);
    else if (!log_store_from_leader(idx, entry_term, data,
                                    idx <= commit_index, prev_term,
                                    &truncated))
    {
        SPI_finish();
        LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
        PgbCtl->repl_rejected++;
        LWLockRelease(PgbCtl->lock);
        PG_RETURN_NULL();
    }
    committed = Min(commit_index, idx);
    if (committed > 0)
        log_mark_committed(committed);
    if (truncated)
        log_lower_marks();
    SPI_finish();

    note_log(idx, committed, false);

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    now_at = PgbCtl->log_index;
    LWLockRelease(PgbCtl->lock);

    PG_RETURN_INT64(now_at);
}

/*
 * rpc_log_since(from_index) -> setof (log_index, term, data, committed)
 *
 * Every entry this node holds after from_index, for a peer catching up.
 */
Datum
pgbully_rpc_log_since(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    Oid         types[1] = {INT8OID};
    Datum       args[1];
    uint64      i;
    int         rc;

    require_shmem();

    InitMaterializedSRF(fcinfo, 0);

    args[0] = PG_GETARG_DATUM(0);

    SPI_connect();
    rc = SPI_execute_with_args(
        "SELECT log_index, term, data, committed FROM pgbully.log"
        " WHERE log_index > $1 ORDER BY log_index",
        1, types, args, NULL, true, 0);

    if (rc == SPI_OK_SELECT)
    {
        for (i = 0; i < SPI_processed; i++)
        {
            Datum       values[4];
            bool        nulls[4];
            int         c;

            for (c = 0; c < 4; c++)
                values[c] = SPI_getbinval(SPI_tuptable->vals[i],
                                          SPI_tuptable->tupdesc, c + 1,
                                          &nulls[c]);

            /* The data may be toasted; the tuplestore must own a plain copy. */
            if (!nulls[2])
                values[2] = PointerGetDatum(PG_DETOAST_DATUM_COPY(values[2]));

            tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc,
                                 values, nulls);
        }
    }
    SPI_finish();

    return (Datum) 0;
}
