/*-------------------------------------------------------------------------
 *
 * kv.c
 *      A leader-owned key/value store for pgBully.
 *
 * The Bully algorithm settles which node leads and stops there: there is no
 * quorum and no replicated log to build a consensus store on.  What it does
 * give us is a single agreed leader and a monotonic term, and that is enough
 * for a store with clearly stated -- and clearly weaker -- guarantees:
 *
 *   writes       are accepted only on the leader.  A write on a follower is
 *                refused rather than forwarded, so a caller always knows
 *                which node its data went to.
 *
 *   ordering     every accepted write takes the next version from a counter
 *                the leader owns, and carries the term it was written under.
 *                A peer applies a row only if the term is at least its own
 *                and the version is newer than what it already holds, so a
 *                deposed leader's late writes are dropped on arrival.
 *
 *   replication  before kv_put()/kv_delete() return, the row is held on the
 *                peers -- pending, invisible -- and the call reports whether
 *                a majority holds it: true, or NULL after
 *                pgbully.kv_write_timeout.  The leader's commit pushes the
 *                row to every reachable peer, in bounded time, and makes it
 *                visible; its rollback discards it.  An unreachable peer
 *                does not fail the write.
 *
 *   catch-up     the leader advertises its version on every heartbeat.  A
 *                follower that finds itself behind pulls the rows it missed
 *                from the leader before answering a read, so a peer that was
 *                down or partitioned heals itself.
 *
 *   reads        are local, and therefore may be stale by up to one
 *                heartbeat.
 *
 * What this is not: quorum-replicated.  A write is durable on the leader, and
 * kv_put() can report that a majority held it, but elections never look at
 * who holds what.  After a partition the two sides' stores are reconciled,
 * and the side whose rows carry the newer term wins, majority or not; see
 * "Reconciling after a change of leader" below.  Do not use it for anything that must not be
 * lost.  It is meant for cluster-scoped configuration -- which node is
 * active, where a job should run -- that any node can read without a round
 * trip.
 *
 * The rows live in the pgbully.kv table.  The version counter lives in shared
 * memory, re-seeded from the table on first use after a restart, so the
 * worker can advertise it without holding a database connection of its own.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "catalog/namespace.h"
#include "catalog/pg_type.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "libpq-fe.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "postmaster/bgworker.h"
#include "storage/ipc.h"
#include "storage/lock.h"
#include "storage/lwlock.h"
#include "tcop/tcopprot.h"
#include "utils/acl.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/json.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
#include "utils/timestamp.h"

#include "compat.h"
#include "pgbully.h"

/* public surface */
PG_FUNCTION_INFO_V1(pgbully_kv_put);
PG_FUNCTION_INFO_V1(pgbully_kv_get);
PG_FUNCTION_INFO_V1(pgbully_kv_delete);
PG_FUNCTION_INFO_V1(pgbully_kv_exists);
PG_FUNCTION_INFO_V1(pgbully_kv_list_keys);
PG_FUNCTION_INFO_V1(pgbully_kv_get_stats);
PG_FUNCTION_INFO_V1(pgbully_kv_compact);
PG_FUNCTION_INFO_V1(pgbully_kv_reset);
PG_FUNCTION_INFO_V1(pgbully_kv_sync);
PG_FUNCTION_INFO_V1(pgbully_kv_put_local);
PG_FUNCTION_INFO_V1(pgbully_kv_delete_local);

/* inbound replication handlers, called by the leader over libpq */
PG_FUNCTION_INFO_V1(pgbully_rpc_kv_apply);
PG_FUNCTION_INFO_V1(pgbully_rpc_kv_since);
PG_FUNCTION_INFO_V1(pgbully_rpc_kv_stage);
PG_FUNCTION_INFO_V1(pgbully_rpc_kv_discard);
PG_FUNCTION_INFO_V1(pgbully_rpc_kv_reconcile);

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

/* True if this node currently holds leadership. */
static bool
is_leader(void)
{
    bool        leader;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    leader = (PgbCtl->state == PGB_LEADER &&
              PgbCtl->leader_id == PgbCtl->my_node_id);
    LWLockRelease(PgbCtl->lock);

    return leader;
}

/*
 * Refuse a write on a follower, naming the leader so the caller knows where
 * to send it.
 */
static void
require_leader(const char *what)
{
    int32       leader;

    if (is_leader())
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
             errhint("Key/value writes must be issued on the leader.")));
}

/*
 * The highest version this node has issued or applied.  Used once per backend
 * to seed the shared counter after a restart, since the worker cannot read
 * the tables.
 *
 * The rows alone are not enough: kv_reset() empties the table, kv_compact()
 * drops tombstones and kv_delete_local() drops a row, so max(version) can be
 * far below the version the cluster has reached.  Seeding from it would hand
 * out version numbers the followers already hold, and they would ignore
 * every new write.  Each of those records the highest version it removes in
 * pgbully.kv_state, and the seed is the greater of the two.  Ordinary writes
 * leave pgbully.kv_state alone; see raise_marks().
 */
static int64
max_stored_version(int64 *synced, int64 *reset)
{
    int64       v = 0;
    int         rc;

    *synced = 0;
    *reset = 0;
    rc = SPI_execute("SELECT greatest("
                     " (SELECT coalesce(max(version), 0) FROM pgbully.kv),"
                     " (SELECT coalesce(max(high_water), 0) FROM pgbully.kv_state)),"
                     " (SELECT coalesce(max(synced), 0) FROM pgbully.kv_state),"
                     " (SELECT coalesce(max(reset_version), 0) FROM pgbully.kv_state)",
                     true, 1);
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        int64      *out[3] = {&v, synced, reset};
        int         c;

        for (c = 0; c < 3; c++)
        {
            bool        isnull;
            Datum       d = SPI_getbinval(SPI_tuptable->vals[0],
                                          SPI_tuptable->tupdesc, c + 1,
                                          &isnull);

            if (!isnull)
                *out[c] = DatumGetInt64(d);
        }
    }
    return v;
}

/*
 * Re-seed the shared version counter from the table.
 *
 * Shared memory does not survive a restart but the table does, so the first
 * backend to touch the store after startup has to put the counter back.  It
 * matters beyond bookkeeping: until this runs the leader would advertise
 * version 0 on its heartbeats, and every follower would conclude it was
 * already up to date.  Caller must be inside SPI.
 */
static void
ensure_seeded(void)
{
    int64       seed;
    int64       synced;
    int64       reset;
    bool        needed;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    needed = !PgbCtl->kv_seeded;
    LWLockRelease(PgbCtl->lock);

    if (!needed)
        return;

    seed = max_stored_version(&synced, &reset);

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (!PgbCtl->kv_seeded)
    {
        if (seed > PgbCtl->kv_version)
            PgbCtl->kv_version = seed;
        if (synced > PgbCtl->kv_synced)
            PgbCtl->kv_synced = synced;
        if (reset > PgbCtl->kv_reset_version)
            PgbCtl->kv_reset_version = reset;
        PgbCtl->kv_seeded = true;
    }
    LWLockRelease(PgbCtl->lock);
}

/*
 * Hand out the next version for a write on the leader.  Caller must be inside
 * SPI.
 */
static void ensure_push_callbacks(void);

static int64
next_version(void)
{
    int64       v;

    ensure_seeded();

    ensure_push_callbacks();

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    v = ++PgbCtl->kv_version;
    PgbCtl->kv_synced = v;     /* the leader's own versions have no holes */
    pgbully_inflight_note(v);  /* not advertised until the transaction ends */
    LWLockRelease(PgbCtl->lock);

    return v;
}

/*
 * Persist the marks: raise the high-water mark to at least high, the
 * contiguous mark to at least synced and the last reset to at least reset.
 * Pass 0 to leave one alone.  Caller must be inside SPI.
 *
 * pgbully.kv_state is a single row, and a row lock is held until the
 * transaction ends, so the way it is written decides who waits for whom.
 * Writing it from every key/value write would serialize the leader's writers
 * and, on a follower, let one idle transaction that caught up block every
 * push from the leader.  So:
 *
 *   - the row is not touched, and so not locked, when it already holds as
 *     much;
 *   - the high-water mark and the last reset are needed for correctness, so
 *     they are written and waited for.  Only kv_reset(), kv_compact() and
 *     kv_delete_local() raise them, rarely; an ordinary write does not, since
 *     the version it stores in pgbully.kv already counts towards the seed;
 *   - the contiguous mark only saves a restarted follower from fetching rows
 *     again, and a lower one is always safe, so it is written only when no
 *     one else holds the row, and never waited for.  The transaction that
 *     holds it, or a later push, persists a mark at least as far along.
 */
static void
raise_marks(int64 high, int64 synced, int64 reset)
{
    Oid         types[3] = {INT8OID, INT8OID, INT8OID};
    Datum       values[3];
    int         rc;

    values[0] = Int64GetDatum(high);
    values[1] = Int64GetDatum(synced);
    values[2] = Int64GetDatum(reset);

    rc = SPI_execute_with_args(
        "SELECT 1 FROM pgbully.kv_state"
        " WHERE high_water >= $1 AND synced >= $2 AND reset_version >= $3",
        3, types, values, NULL, false, 1);
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
        return;

    if (high > 0 || reset > 0)
    {
        SPI_execute_with_args(
            "INSERT INTO pgbully.kv_state AS s (high_water, synced, reset_version)"
            " VALUES ($1, $2, $3)"
            " ON CONFLICT (id) DO UPDATE"
            "    SET high_water = greatest(s.high_water, excluded.high_water),"
            "        synced = greatest(s.synced, excluded.synced),"
            "        reset_version = greatest(s.reset_version, excluded.reset_version)"
            "  WHERE excluded.high_water > s.high_water"
            "     OR excluded.synced > s.synced"
            "     OR excluded.reset_version > s.reset_version",
            3, types, values, NULL, false, 0);
        return;
    }

    /*
     * Locking a row that a concurrent transaction has changed since this
     * one's snapshot is a serialization failure under REPEATABLE READ, so
     * there the contiguous mark is left for a later write to persist.
     */
    if (synced <= 0 || IsolationUsesXactSnapshot())
        return;

    SPI_execute_with_args(
        "UPDATE pgbully.kv_state SET synced = $1"
        " WHERE synced < $1"
        "   AND id = (SELECT id FROM pgbully.kv_state WHERE synced < $1"
        "             FOR UPDATE SKIP LOCKED)",
        1, types + 1, values + 1, NULL, false, 0);
    if (SPI_processed > 0)
        return;

    /* The row is created on first use. */
    SPI_execute_with_args(
        "INSERT INTO pgbully.kv_state (synced)"
        " SELECT $1 WHERE NOT EXISTS (SELECT 1 FROM pgbully.kv_state)"
        " ON CONFLICT (id) DO NOTHING",
        1, types + 1, values + 1, NULL, false, 0);
}

static void
raise_high_water(int64 v)
{
    raise_marks(v, 0, 0);
}

/* -------------------------------------------------------------------------
 * Shared-memory marks at commit
 *
 * Catching up and applying a reset change pgbully.kv inside the caller's
 * transaction, but the marks in shared memory are not transactional.  Raised
 * at once, they would outlive a rollback: a follower whose reader rolled back
 * would keep claiming rows it no longer holds and never fetch them again,
 * and a leader whose kv_reset() rolled back would keep refusing rows below a
 * reset that never happened.  So these marks are collected here and
 * published by the transaction's commit.  A rollback, or rolling back to a
 * savepoint that recorded any of them, forgets them; the node then just
 * looks behind, and the next read catches up again.
 *
 * Publishing only ever raises a mark, never lowers it.
 * ------------------------------------------------------------------------- */

typedef struct DeferredMarks
{
    bool        set;
    int         level;          /* deepest nest level that recorded one */
    int64       version;
    int64       synced;
    int64       reset;
    int64       verified_term;  /* see verify_with_leader() */
} DeferredMarks;

static DeferredMarks deferred_marks;
static bool mark_callbacks_registered = false;

static void
forget_marks(void)
{
    memset(&deferred_marks, 0, sizeof(deferred_marks));
}

static void
marks_xact_callback(XactEvent event, void *arg)
{
    switch (event)
    {
        case XACT_EVENT_COMMIT:
            if (deferred_marks.set)
            {
                LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
                if (deferred_marks.version > PgbCtl->kv_version)
                    PgbCtl->kv_version = deferred_marks.version;
                if (deferred_marks.synced > PgbCtl->kv_synced)
                    PgbCtl->kv_synced = deferred_marks.synced;
                if (deferred_marks.reset > PgbCtl->kv_reset_version)
                    PgbCtl->kv_reset_version = deferred_marks.reset;
                if (deferred_marks.verified_term > PgbCtl->kv_verified_term)
                    PgbCtl->kv_verified_term = deferred_marks.verified_term;
                LWLockRelease(PgbCtl->lock);
            }
            forget_marks();
            break;

        case XACT_EVENT_ABORT:
        case XACT_EVENT_PREPARE:
            /*
             * A prepared transaction commits later, perhaps in another
             * session, where nothing would publish these.  Leaving them
             * unpublished costs at most one more catch-up.
             */
            forget_marks();
            break;

        default:
            break;
    }
}

static void
marks_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                       SubTransactionId parentSubid, void *arg)
{
    int         level = GetCurrentTransactionNestLevel();

    if (!deferred_marks.set || deferred_marks.level < level)
        return;

    if (event == SUBXACT_EVENT_ABORT_SUB)
        forget_marks();
    else if (event == SUBXACT_EVENT_COMMIT_SUB)
        deferred_marks.level = level - 1;
}

/* Publish these marks when the current transaction commits.  0 leaves one. */
static void
defer_marks(int64 version, int64 synced, int64 reset)
{
    if (!mark_callbacks_registered)
    {
        RegisterXactCallback(marks_xact_callback, NULL);
        RegisterSubXactCallback(marks_subxact_callback, NULL);
        mark_callbacks_registered = true;
    }

    deferred_marks.set = true;
    deferred_marks.level = Max(deferred_marks.level,
                               GetCurrentTransactionNestLevel());
    deferred_marks.version = Max(deferred_marks.version, version);
    deferred_marks.synced = Max(deferred_marks.synced, synced);
    deferred_marks.reset = Max(deferred_marks.reset, reset);
}

/*
 * Apply a kv_reset() at the given version: drop every row older than it and
 * remember the reset, durably, so that no older row is ever let back in.
 * Rows newer than the reset stay: they may have arrived first.
 *
 * The reset carries the leader's version, and a node holding less is raised
 * to it, so that it stops looking behind.  Nothing is ever lowered, though:
 * on the leader the version was taken before the deletes above, which can
 * wait behind other writers' row locks, and every version handed out in the
 * meantime is still in use.  Rewinding the counter would hand those out a
 * second time.
 *
 * The marks in shared memory are raised when the transaction commits, not
 * here: a kv_reset() that rolls back must not leave the node refusing rows
 * below a reset that never happened.  Caller must be inside SPI.
 */
static void
apply_reset(int64 version)
{
    Oid         types[1] = {INT8OID};
    Datum       values[1];

    values[0] = Int64GetDatum(version);
    SPI_execute_with_args("DELETE FROM pgbully.kv WHERE version < $1",
                          1, types, values, NULL, false, 0);
    SPI_execute_with_args("DELETE FROM pgbully.kv_pending WHERE version < $1",
                          1, types, values, NULL, false, 0);
    raise_marks(version, version, version);

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    PgbCtl->kv_seeded = true;
    LWLockRelease(PgbCtl->lock);

    defer_marks(version, version, version);
}

/*
 * True if a row at this version predates a reset this node has applied,
 * counting one this transaction applied and has yet to commit.
 */
static bool
before_reset(int64 version)
{
    bool        stale;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    stale = version <= PgbCtl->kv_reset_version;
    LWLockRelease(PgbCtl->lock);
    return stale || version <= deferred_marks.reset;
}

/*
 * Record that this node holds version v and, when contiguous is true, every
 * version below it as well.  Otherwise the contiguous mark moves only when v
 * is the very next version: a push that arrives after one that was lost
 * leaves the hole visible, so the next read pulls it.  Caller must be inside
 * SPI.
 */
static void
note_applied(int64 v, bool contiguous)
{
    int64       synced = 0;

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (v > PgbCtl->kv_version)
        PgbCtl->kv_version = v;
    if (contiguous ? v > PgbCtl->kv_synced : v == PgbCtl->kv_synced + 1)
    {
        PgbCtl->kv_synced = v;
        synced = v;
    }
    PgbCtl->kv_seeded = true;
    LWLockRelease(PgbCtl->lock);

    if (synced > 0)
        raise_marks(0, synced, 0);
}

/*
 * Write one row into pgbully.kv, keeping the newer version when a row is
 * already there.  At the same version, the row written at the higher term
 * wins: two leaders on either side of a partition can number different
 * writes alike.  Caller must be inside SPI.  Returns true if the row landed.
 */
static bool
store_row(const char *key, const char *value, bool deleted,
          int64 version, int64 term)
{
    Oid         types[5] = {TEXTOID, TEXTOID, BOOLOID, INT8OID, INT8OID};
    Datum       values[5];
    char        nulls[5] = {' ', ' ', ' ', ' ', ' '};
    int         rc;

    values[0] = CStringGetTextDatum(key);
    if (value == NULL)
    {
        values[1] = (Datum) 0;
        nulls[1] = 'n';
    }
    else
        values[1] = CStringGetTextDatum(value);
    values[2] = BoolGetDatum(deleted);
    values[3] = Int64GetDatum(version);
    values[4] = Int64GetDatum(term);

    rc = SPI_execute_with_args(
        "INSERT INTO pgbully.kv AS k (key, value, deleted, version, term, updated_at)"
        " VALUES ($1, $2, $3, $4, $5, now())"
        " ON CONFLICT (key) DO UPDATE"
        "    SET value = excluded.value,"
        "        deleted = excluded.deleted,"
        "        version = excluded.version,"
        "        term = excluded.term,"
        "        updated_at = excluded.updated_at"
        "  WHERE excluded.version > k.version"
        "     OR (excluded.version = k.version AND excluded.term > k.term)",
        5, types, values, nulls, false, 0);

    if (rc != SPI_OK_INSERT && rc != SPI_OK_INSERT_RETURNING)
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pgbully: could not store key \"%s\"", key)));

    /*
     * No need to raise the high-water mark: the row itself counts towards
     * the seed until something removes it; see max_stored_version().
     */
    return SPI_processed > 0;
}

/* -------------------------------------------------------------------------
 * Replication at commit
 *
 * A write becomes visible on the peers only once the leader's transaction
 * commits.  The pushes go over separate autocommit connections, so making
 * the row visible from inside the transaction would hand the peers a row the
 * leader might still roll back -- and a peer, once it has a row, keeps it.
 * Each write queues its push instead, and the commit callback sends the
 * queue.
 *
 * kv_put() and kv_delete() also hold the row on the peers before they
 * return, so that they can say whether a majority has it (see stage_write()).
 * A held row is pending: kept in pgbully.kv_pending, invisible to every read,
 * and made visible only by the push at commit.  When the write is rolled
 * back instead, the peers that were sent it are told to drop it.
 *
 * The queue lives in TopTransactionContext.  Every entry remembers the
 * subtransaction that queued it, so rolling back to a savepoint moves that
 * savepoint's entries to the discard list and keeps the rest.
 *
 * The callbacks run after the transaction has ended, with interrupts held,
 * so the client waits for them and cannot cancel them.  They therefore send
 * each peer its rows in batches (see pgbully_send_kv_apply_batch()), contact
 * a peer no more once a call to it has failed, and give up on whatever is
 * left once a deadline has passed or the backend has been asked to cancel or
 * terminate.  A row that a peer does not get this way reaches it when it
 * next catches up; see catch_up().
 * ------------------------------------------------------------------------- */

typedef struct PendingPush
{
    char       *key;
    char       *value;
    bool        deleted;
    int64       version;
    int64       term;
    int         level;          /* transaction nest level that queued it */

    /* kv_put()/kv_delete() only; cmd is 0 for anything else */
    int64       cmd;            /* command id in the command ring */
    int32       needed;         /* nodes that make a majority */
    int32       acked;          /* nodes that held it, the leader included */
    int         npeers;         /* peers it was offered to */
    int32       peer_ids[PGBULLY_MAX_NODES];
    bool        sent[PGBULLY_MAX_NODES];    /* the row went out to this one */
    bool        held[PGBULLY_MAX_NODES];    /* and it confirmed holding it */
} PendingPush;

static List *pending_pushes = NIL;
static List *discarded_pushes = NIL;
static bool push_callbacks_registered = false;

/*
 * Peers this transaction could not connect to while holding a write on them.
 * kv_put() and kv_delete() stop offering writes to them, and the commit does
 * not push to them, until the transaction ends.
 */
static int32 unreachable_ids[PGBULLY_MAX_NODES];
static int  n_unreachable = 0;

static bool
peer_unreachable(int32 node_id)
{
    int         i;

    for (i = 0; i < n_unreachable; i++)
    {
        if (unreachable_ids[i] == node_id)
            return true;
    }
    return false;
}

static void
note_unreachable(int32 node_id)
{
    if (!peer_unreachable(node_id) && n_unreachable < PGBULLY_MAX_NODES)
        unreachable_ids[n_unreachable++] = node_id;
}

/* Rows per call when the commit settles its writes on a peer. */
#define PUSH_BATCH_ROWS 100

/*
 * One callback's worth of telling the peers what became of the writes: the
 * current membership, and the deadline for the whole of it.
 *
 * Each peer is sent its first batch whatever the time, so that one peer that
 * hangs cannot use up the time of those after it; a peer whose call fails is
 * not contacted again.  The deadline stops the later batches, which only a
 * transaction of more than PUSH_BATCH_ROWS writes has.  The batches go round
 * the peers in turn, so each peer gets as far as the others.  The time spent
 * is therefore bounded by the deadline plus a call or two per peer, each
 * bounded by pgbully.connect_timeout, however many rows the transaction
 * wrote.
 */
typedef struct PushRound
{
    PgbPeer     peers[PGBULLY_MAX_NODES];
    int         npeers;
    int         budget_ms;
    TimestampTz deadline;
    bool        given_up;
} PushRound;

static void
push_round_begin(PushRound *r)
{
    int32       my_id;
    int         n;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    n = PgbCtl->npeers;
    my_id = PgbCtl->my_node_id;
    r->npeers = 0;
    for (i = 0; i < n; i++)
    {
        if (PgbCtl->peers[i].in_use && PgbCtl->peers[i].node_id != my_id)
            r->peers[r->npeers++] = PgbCtl->peers[i];
    }
    LWLockRelease(PgbCtl->lock);

    /*
     * As long as kv_put() may wait for a write to be held, and never less
     * than one connection attempt, so that pgbully.kv_write_timeout = 0 does
     * not cut the push short.
     */
    r->budget_ms = Max(pgbully_kv_write_timeout_ms, pgbully_connect_timeout_ms);
    r->deadline = TimestampTzPlusMilliseconds(GetCurrentTimestamp(),
                                              r->budget_ms);
    r->given_up = false;
}

/*
 * May the round send another batch?  A first batch only waits for nobody to
 * have asked this backend to cancel or terminate: interrupts are held, so
 * that request would otherwise wait for the whole push.  A later one also
 * needs the deadline not to have passed.
 */
static bool
push_round_go(PushRound *r, bool first)
{
    if (!r->given_up &&
        (QueryCancelPending || ProcDiePending ||
         (!first && GetCurrentTimestamp() >= r->deadline)))
        r->given_up = true;
    return !r->given_up;
}

static void
push_round_end(PushRound *r)
{
    if (r->given_up)
        ereport(LOG,
                (errmsg("pgbully: stopped settling key/value writes on the peers early"),
                 errdetail("The deadline of %d ms passed, or the session was asked to stop.",
                           r->budget_ms),
                 errhint("The peers settle the remaining writes when they next catch up.")));
}

/* Push the committed writes, and record on each command how far it got. */
static void
send_pending(PushRound *r, List *pushes)
{
    int         n = list_length(pushes);
    PendingPush **rows;
    const char **keys;
    const char **values;
    bool       *deleted;
    int64      *versions;
    int64      *terms;
    int        *applied;
    ListCell   *lc;
    int         j = 0;
    int         p;
    int         start;
    int         k;

    if (n == 0)
        return;

    rows = palloc(sizeof(PendingPush *) * n);
    keys = palloc(sizeof(char *) * n);
    values = palloc(sizeof(char *) * n);
    deleted = palloc(sizeof(bool) * n);
    versions = palloc(sizeof(int64) * n);
    terms = palloc(sizeof(int64) * n);
    applied = palloc(sizeof(int) * n);

    /* In the order they were written, so a peer takes them in that order. */
    foreach(lc, pushes)
    {
        PendingPush *pp = (PendingPush *) lfirst(lc);

        rows[j] = pp;
        keys[j] = pp->key;
        values[j] = pp->value;
        deleted[j] = pp->deleted;
        versions[j] = pp->version;
        terms[j] = pp->term;
        applied[j] = 1;         /* the leader */
        j++;
    }

    for (start = 0; start < n && !r->given_up; start += PUSH_BATCH_ROWS)
    {
        int         m = Min(PUSH_BATCH_ROWS, n - start);

        for (p = 0; p < r->npeers; p++)
        {
            int32       id = r->peers[p].node_id;

            if (peer_unreachable(id))
                continue;
            if (!push_round_go(r, start == 0))
                break;
            if (pgbully_send_kv_apply_batch(&r->peers[p], m, keys + start,
                                            values + start, deleted + start,
                                            versions + start,
                                            terms + start) != PGB_RPC_OK)
            {
                note_unreachable(id);
                continue;
            }
            for (k = start; k < start + m; k++)
                applied[k]++;
        }
    }

    for (j = 0; j < n; j++)
    {
        PendingPush *pp = rows[j];

        if (pp->cmd <= 0)
            continue;

        if (applied[j] >= pp->needed)
            pgbully_command_report(pp->cmd, PGB_CMD_APPLIED, NULL,
                                   pp->version, applied[j], pp->needed);
        else
        {
            char        msg[PGBULLY_CMD_ERROR_LEN];

            snprintf(msg, sizeof(msg),
                     "committed on the leader and applied on %d of %d "
                     "required nodes; the others apply it when they catch up",
                     applied[j], pp->needed);
            pgbully_command_report(pp->cmd, PGB_CMD_PROPOSED, msg,
                                   pp->version, applied[j], pp->needed);
        }
    }
}

/*
 * Tell every peer a rolled-back write was sent to that it is not coming.
 * A peer that misses this drops the row on its own later; see catch_up().
 */
static void
send_discards(PushRound *r, List *pushes)
{
    int         n = list_length(pushes);
    const char **keys[PGBULLY_MAX_NODES];
    int64      *versions[PGBULLY_MAX_NODES];
    int         count[PGBULLY_MAX_NODES];
    int         most = 0;
    int         p;
    int         start;

    if (n == 0)
        return;

    /* The rows that went out to each peer. */
    for (p = 0; p < r->npeers; p++)
    {
        int32       id = r->peers[p].node_id;
        ListCell   *lc;

        keys[p] = palloc(sizeof(char *) * n);
        versions[p] = palloc(sizeof(int64) * n);
        count[p] = 0;

        foreach(lc, pushes)
        {
            PendingPush *pp = (PendingPush *) lfirst(lc);
            int         i;

            for (i = 0; i < pp->npeers; i++)
            {
                if (pp->peer_ids[i] == id && pp->sent[i])
                {
                    keys[p][count[p]] = pp->key;
                    versions[p][count[p]] = pp->version;
                    count[p]++;
                    break;
                }
            }
        }
        most = Max(most, count[p]);
    }

    for (start = 0; start < most && !r->given_up; start += PUSH_BATCH_ROWS)
    {
        for (p = 0; p < r->npeers; p++)
        {
            int32       id = r->peers[p].node_id;

            if (count[p] <= start || peer_unreachable(id))
                continue;
            if (!push_round_go(r, start == 0))
                break;
            if (pgbully_send_kv_discard_batch(&r->peers[p],
                                              Min(PUSH_BATCH_ROWS, count[p] - start),
                                              keys[p] + start,
                                              versions[p] + start) != PGB_RPC_OK)
                note_unreachable(id);
        }
    }
}

/* Mark the commands of rolled-back writes as failed. */
static void
fail_commands(List *pushes, const char *why)
{
    ListCell   *lc;

    foreach(lc, pushes)
    {
        PendingPush *pp = (PendingPush *) lfirst(lc);

        if (pp->cmd > 0)
            pgbully_command_report(pp->cmd, PGB_CMD_FAILED, why,
                                   pp->version, pp->acked, pp->needed);
    }
}

static void
push_xact_callback(XactEvent event, void *arg)
{
    List       *pushes = pending_pushes;
    List       *discards = discarded_pushes;

    switch (event)
    {
        case XACT_EVENT_PRE_PREPARE:
            /*
             * COMMIT PREPARED may run in another session, or after a restart,
             * where nothing would send the queue; the peers would silently
             * miss the writes.
             */
            if (pushes != NIL)
                ereport(ERROR,
                        (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                         errmsg("cannot PREPARE a transaction that has written to the pgBully key/value store")));
            break;

        case XACT_EVENT_COMMIT:
        case XACT_EVENT_ABORT:
        case XACT_EVENT_PREPARE:
            /* Its versions are settled now: committed and visible, or gone. */
            LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
            pgbully_inflight_clear();
            LWLockRelease(PgbCtl->lock);

            pending_pushes = NIL;
            discarded_pushes = NIL;
            if (event == XACT_EVENT_ABORT)
            {
                fail_commands(pushes, "the transaction was rolled back");
                discards = list_concat(discards, pushes);
                pushes = NIL;
            }
            if (pushes == NIL && discards == NIL)
            {
                n_unreachable = 0;
                break;
            }

            /*
             * The transaction has ended, so an error here could not change
             * its outcome; it would only turn into a PANIC.  Pushing is best
             * effort anyway -- a peer that misses a push or a discard settles
             * the row when it next catches up -- so report the failure and
             * move on.
             */
            PG_TRY();
            {
                PushRound   round;

                /*
                 * A peer this transaction could not connect to while holding
                 * its writes is left out: trying again moments later would
                 * most likely only wait out another connection attempt.
                 * Committed rows go first, as they matter more than discards,
                 * which a peer also settles by itself.
                 */
                push_round_begin(&round);
                send_pending(&round, pushes);
                send_discards(&round, discards);
                push_round_end(&round);
            }
            PG_CATCH();
            {
                FlushErrorState();
                ereport(WARNING,
                        (errmsg("pgbully: could not tell the peers the outcome of key/value writes"),
                         errdetail("The peers settle them when they next catch up.")));
            }
            PG_END_TRY();
            n_unreachable = 0;
            break;

        default:
            break;
    }
}

static void
push_subxact_callback(SubXactEvent event, SubTransactionId mySubid,
                      SubTransactionId parentSubid, void *arg)
{
    int         level = GetCurrentTransactionNestLevel();
    ListCell   *lc;

    if (pending_pushes == NIL)
        return;

    if (event == SUBXACT_EVENT_ABORT_SUB)
    {
        foreach(lc, pending_pushes)
        {
            PendingPush *pp = (PendingPush *) lfirst(lc);

            if (pp->level >= level)
            {
                MemoryContext old = MemoryContextSwitchTo(TopTransactionContext);

                if (pp->cmd > 0)
                    pgbully_command_report(pp->cmd, PGB_CMD_FAILED,
                                           "rolled back to a savepoint",
                                           pp->version, pp->acked, pp->needed);
                discarded_pushes = lappend(discarded_pushes, pp);
                MemoryContextSwitchTo(old);
                pending_pushes = foreach_delete_current(pending_pushes, lc);
            }
        }
    }
    else if (event == SUBXACT_EVENT_COMMIT_SUB)
    {
        /* The parent now owns them. */
        foreach(lc, pending_pushes)
        {
            PendingPush *pp = (PendingPush *) lfirst(lc);

            if (pp->level >= level)
                pp->level = level - 1;
        }
    }
}

static void
ensure_push_callbacks(void)
{
    if (!push_callbacks_registered)
    {
        RegisterXactCallback(push_xact_callback, NULL);
        RegisterSubXactCallback(push_subxact_callback, NULL);
        push_callbacks_registered = true;
    }
}

/*
 * Queue a row to be pushed to every peer when this transaction commits.
 * cmd is the command to report the outcome on, or 0.
 */
static PendingPush *
queue_push(const char *key, const char *value, bool deleted,
           int64 version, int64 term, int64 cmd)
{
    MemoryContext old;
    PendingPush *pp;

    ensure_push_callbacks();

    old = MemoryContextSwitchTo(TopTransactionContext);
    pp = palloc0(sizeof(PendingPush));
    pp->key = pstrdup(key);
    pp->value = value ? pstrdup(value) : NULL;
    pp->deleted = deleted;
    pp->version = version;
    pp->term = term;
    pp->level = GetCurrentTransactionNestLevel();
    pp->cmd = cmd;
    pending_pushes = lappend(pending_pushes, pp);
    MemoryContextSwitchTo(old);

    return pp;
}

/* -------------------------------------------------------------------------
 * Holding a write on a majority
 *
 * The Bully algorithm gives no quorum, so pgBully cannot make the commit
 * itself depend on the peers.  What kv_put() and kv_delete() can do is find
 * out, before they return, whether a majority of the configured nodes holds
 * the row, durably, ready to make it visible at the leader's commit:
 *
 *   true   a majority -- the leader counted as one -- holds the row.  It
 *          becomes visible on each of them when the caller's transaction
 *          commits, and not at all if it rolls back.
 *   NULL   no majority confirmed within pgbully.kv_write_timeout.  The write
 *          is still part of the caller's transaction and, if that commits,
 *          is applied on the leader and pushed to the peers as usual.
 *   false  the write was rejected: a peer is at a newer term, so this node is
 *          no longer the leader it thinks it is.  Nothing was written.
 *
 * A held row lives in pgbully.kv_pending on the peer, where no read sees it.
 * It is settled by the push at commit, by a discard at rollback, or -- when
 * either message is lost -- from the leader's committed rows the next time
 * the peer catches up.
 * ------------------------------------------------------------------------- */

typedef enum StageOutcome
{
    STAGE_CONFIRMED,
    STAGE_UNCONFIRMED,
    STAGE_REJECTED
} StageOutcome;

static StageOutcome
stage_write(PendingPush *pp, int64 *higher_term)
{
    PgbPeer     all[PGBULLY_MAX_NODES];
    PgbPeer     others[PGBULLY_MAX_NODES];
    bool        unreachable[PGBULLY_MAX_NODES];
    int         npeers;
    int         nothers = 0;
    int32       my_id;
    int         total;
    int         held;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    npeers = PgbCtl->npeers;
    my_id = PgbCtl->my_node_id;
    memcpy(all, PgbCtl->peers, sizeof(PgbPeer) * npeers);
    LWLockRelease(PgbCtl->lock);

    total = 1;
    for (i = 0; i < npeers; i++)
    {
        if (!all[i].in_use || all[i].node_id == my_id)
            continue;
        total++;

        /*
         * A peer that could not be reached for an earlier write of this
         * transaction is not offered this one: each offer would wait out
         * another connection attempt.  It still counts towards the majority.
         */
        if (peer_unreachable(all[i].node_id))
            continue;
        pp->peer_ids[nothers] = all[i].node_id;
        others[nothers++] = all[i];
    }
    pp->npeers = nothers;

    pp->needed = total / 2 + 1;
    pp->acked = 1;
    *higher_term = 0;

    if (pp->acked >= pp->needed)
        return STAGE_CONFIRMED;
    if (pgbully_kv_write_timeout_ms <= 0)
        return STAGE_UNCONFIRMED;

    held = pgbully_stage_kv_write(others, nothers, pp->key, pp->value,
                                  pp->deleted, pp->version, pp->term,
                                  TimestampTzPlusMilliseconds(GetCurrentTimestamp(),
                                                              pgbully_kv_write_timeout_ms),
                                  pp->needed - 1, pp->sent, pp->held,
                                  unreachable, higher_term);
    pp->acked = 1 + held;

    for (i = 0; i < nothers; i++)
    {
        if (unreachable[i])
            note_unreachable(pp->peer_ids[i]);
    }

    if (*higher_term > 0)
        return STAGE_REJECTED;
    return pp->acked >= pp->needed ? STAGE_CONFIRMED : STAGE_UNCONFIRMED;
}

/*
 * Delete the held rows a newer leader has made meaningless.  A node that
 * leads holds nothing pending for itself, so anything left over is from a
 * term in which it followed.  Once per term per backend.  Caller must be
 * inside SPI.
 */
static void
purge_old_pending(int64 term)
{
    static int64 purged_term = -1;
    Oid         types[1] = {INT8OID};
    Datum       values[1];

    if (term == purged_term)
        return;

    values[0] = Int64GetDatum(term);
    SPI_execute_with_args("DELETE FROM pgbully.kv_pending WHERE term < $1",
                          1, types, values, NULL, false, 0);
    purged_term = term;
}

/*
 * A row for key at version has been applied, or found superseded: drop every
 * held row for the key it settles.  Caller must be inside SPI.
 */
static void
settle_pending(const char *key, int64 version)
{
    Oid         types[2] = {TEXTOID, INT8OID};
    Datum       values[2];

    values[0] = CStringGetTextDatum(key);
    values[1] = Int64GetDatum(version);
    SPI_execute_with_args("DELETE FROM pgbully.kv_pending"
                          " WHERE key = $1 AND version <= $2",
                          2, types, values, NULL, false, 0);
}

/* The lowest version held pending on this node, or 0.  Inside SPI. */
static int64
oldest_pending(void)
{
    int64       v = 0;

    if (SPI_execute("SELECT min(version) FROM pgbully.kv_pending", true, 1)
        == SPI_OK_SELECT && SPI_processed == 1)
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
 * Drop the held rows a catch-up has just shown the leader does not have.
 *
 * Every row the leader committed, or superseded, was settled as the answer
 * was applied, so what is left was rolled back -- and its discard lost -- or
 * belongs to a transaction still open on the leader.  The two look alike
 * from here, so a row is dropped only once it can no longer be the second:
 * it was written under an older term, or it has been held longer than
 * pgbully.kv_write_timeout.  Dropping one that does commit later loses
 * nothing: the commit pushes the row in full, as for any write.  Inside SPI.
 */
static void
expire_pending(void)
{
    Oid         types[2] = {INT8OID, INT8OID};
    Datum       values[2];

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    values[0] = Int64GetDatum(PgbCtl->term);
    LWLockRelease(PgbCtl->lock);
    values[1] = Int64GetDatum((int64) pgbully_kv_write_timeout_ms);

    SPI_execute_with_args("DELETE FROM pgbully.kv_pending"
                          " WHERE term < $1"
                          "    OR held_at < now() - $2 * interval '1 millisecond'",
                          2, types, values, NULL, false, 0);
}

/* -------------------------------------------------------------------------
 * Reconciling after a change of leader
 *
 * Every write takes the next version from the leader's counter, so a store
 * is a history: the writes of a run of leaders, in version order.  After a
 * partition, the two sides' leaders have numbered different writes alike,
 * and comparing versions alone cannot tell the two histories apart.  Terms
 * can: a store's history term is the highest term of the rows it holds,
 * and of two histories the one with the higher history term is the later
 * leader's, and wins.  Rows are compared at the same version the same way;
 * see store_row().
 *
 * Rows of the current term count too.  A leader may go on leading after a
 * partition heals in the term it wrote in during the partition, and those
 * writes are its side's history.  But a leader's writes in a term are also
 * the latest of all, so a leader that wrote before reconciling would always
 * win; it therefore reconciles before its first write in each term
 * (reconcile_before_write()).
 *
 * Once per term, and before anything else, the members bring their stores
 * into line:
 *
 *   - each follower asks the leader to reconcile (rpc_kv_reconcile()).  The
 *     leader fetches the stores of the members it can reach and, if one has
 *     a later history than its own, takes that store as its own: it drops
 *     its rows that store does not hold, and takes that store's rows.  It
 *     also takes the newer rows of members with the same history;
 *
 *   - the follower then fetches the leader's whole store and takes it as
 *     its own the same way (verify_with_leader()).
 *
 * Rows written in the current term are never dropped: only the current
 * leader writes them.  A dropped row is reported in the server log.  A
 * leader that changes its store this way takes a version for it, a marker
 * that tells followers which already checked their store in this term to
 * check it again; see rpc_kv_since().
 * ------------------------------------------------------------------------- */

/* Advisory lock keys that serialize reconciliation on the leader. */
#define KV_RECONCILE_KEY1   0x7067626C      /* "pgbl" */
#define KV_RECONCILE_KEY2   3

/* The highest version this node holds.  Caller must be inside SPI. */
static int64
spi_max_version(void)
{
    int64       v = 0;

    if (SPI_execute("SELECT coalesce(max(version), 0) FROM pgbully.kv",
                    false, 1) == SPI_OK_SELECT && SPI_processed == 1)
    {
        bool        isnull;

        v = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                        SPI_tuptable->tupdesc, 1, &isnull));
    }
    return v;
}

/* True if history (h1, v1) is later than (h2, v2). */
static bool
history_later(int64 h1, int64 v1, int64 h2, int64 v2)
{
    return h1 > h2 || (h1 == h2 && v1 > v2);
}

/*
 * This node's history: the highest term, and the highest version, of the
 * rows it holds.  Caller must be inside SPI.
 */
static void
local_history(int64 *h, int64 *v)
{
    int         rc;

    *h = 0;
    *v = 0;
    rc = SPI_execute("SELECT coalesce(max(term), 0),"
                     "       coalesce(max(version), 0)"
                     "  FROM pgbully.kv"
                     " WHERE version > 0",
                     false, 1);
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        bool        isnull;

        *h = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                         SPI_tuptable->tupdesc, 1, &isnull));
        *v = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                         SPI_tuptable->tupdesc, 2, &isnull));
    }
}

/* The same for rows fetched from a peer with pgbully_fetch_kv_since(). */
static void
fetched_history(PGresult *res, int64 *h, int64 *v)
{
    int         n = PQntuples(res);
    int         i;

    *h = 0;
    *v = 0;
    for (i = 0; i < n; i++)
    {
        int64       version = strtoll(PQgetvalue(res, i, 3), NULL, 10);
        int64       term = strtoll(PQgetvalue(res, i, 4), NULL, 10);

        if (PQgetvalue(res, i, 0)[0] == '\0' || version <= 0)
            continue;
        if (term > *h)
            *h = term;
        if (version > *v)
            *v = version;
    }
}

/*
 * Take rows fetched from another node's whole store.  With adopt set, the
 * store becomes this node's own: first every row of an earlier term than
 * cur is dropped unless the other store holds the key at the same version
 * or later, then the other store's rows are taken.  Otherwise the rows are
 * only merged in, the newer version of each key winning.  Resets in the
 * answer are applied first.
 *
 * Caller must be inside SPI.  Returns true if anything changed here, and
 * sets *highest to the highest version in the answer.
 */
static bool
take_store(PGresult *res, int64 cur, bool adopt, int32 from_node,
           int64 *highest)
{
    int         n = PQntuples(res);
    bool        changed = false;
    int         i;

    *highest = 0;

    for (i = 0; i < n; i++)
    {
        int64       version = strtoll(PQgetvalue(res, i, 3), NULL, 10);

        if (version > *highest)
            *highest = version;
        if (PQgetvalue(res, i, 0)[0] == '\0' &&
            PQgetvalue(res, i, 2)[0] == 't' && !before_reset(version))
        {
            apply_reset(version);
            changed = true;
        }
    }

    if (adopt)
    {
        Datum      *keys = (Datum *) palloc(sizeof(Datum) * Max(n, 1));
        Datum      *versions = (Datum *) palloc(sizeof(Datum) * Max(n, 1));
        int         m = 0;
        Oid         types[3] = {TEXTARRAYOID, INT8ARRAYOID, INT8OID};
        Datum       args[3];
        uint64      j;
        int         rc;

        for (i = 0; i < n; i++)
        {
            if (PQgetvalue(res, i, 0)[0] == '\0')
                continue;
            keys[m] = CStringGetTextDatum(PQgetvalue(res, i, 0));
            versions[m] = Int64GetDatum(strtoll(PQgetvalue(res, i, 3), NULL, 10));
            m++;
        }
        args[0] = PointerGetDatum(construct_array(keys, m, TEXTOID, -1, false,
                                                  TYPALIGN_INT));
        args[1] = PointerGetDatum(construct_array(versions, m, INT8OID, 8,
                                                  FLOAT8PASSBYVAL,
                                                  TYPALIGN_DOUBLE));
        args[2] = Int64GetDatum(cur);

        rc = SPI_execute_with_args(
            "DELETE FROM pgbully.kv k"
            " WHERE k.version > 0 AND k.term < $3"
            "   AND NOT EXISTS (SELECT 1 FROM unnest($1, $2) AS s(key, version)"
            "                    WHERE s.key = k.key AND s.version >= k.version)"
            " RETURNING k.key, k.version, k.term",
            3, types, args, NULL, false, 0);
        if (rc == SPI_OK_DELETE_RETURNING)
        {
            for (j = 0; j < SPI_processed; j++)
            {
                char       *key = SPI_getvalue(SPI_tuptable->vals[j],
                                               SPI_tuptable->tupdesc, 1);
                char       *ver = SPI_getvalue(SPI_tuptable->vals[j],
                                               SPI_tuptable->tupdesc, 2);
                char       *trm = SPI_getvalue(SPI_tuptable->vals[j],
                                               SPI_tuptable->tupdesc, 3);

                ereport(LOG,
                        (errmsg("pgbully: dropped key \"%s\" at version %s, "
                                "term %s, which node %d does not hold",
                                key ? key : "", ver ? ver : "?",
                                trm ? trm : "?", from_node),
                         errdetail("It was written on the losing side of a "
                                   "partition, or by a deposed leader.")));
            }
            if (SPI_processed > 0)
                changed = true;
        }
    }

    for (i = 0; i < n; i++)
    {
        const char *key = PQgetvalue(res, i, 0);
        int64       version = strtoll(PQgetvalue(res, i, 3), NULL, 10);

        if (key[0] == '\0' || before_reset(version))
            continue;
        if (store_row(key,
                      PQgetisnull(res, i, 1) ? NULL : PQgetvalue(res, i, 1),
                      PQgetvalue(res, i, 2)[0] == 't', version,
                      strtoll(PQgetvalue(res, i, 4), NULL, 10)))
            changed = true;
        settle_pending(key, version);
    }

    return changed;
}

/*
 * As follower, make this node's store match the leader's, once per term:
 * ask the leader to reconcile first, then take its whole store.  Caller must
 * be inside SPI.  Returns false, changing nothing, if the leader could not
 * be asked or no longer leads in our term.
 */
static bool
verify_with_leader(const PgbPeer *leader_peer, int64 cur, int64 advertised)
{
    void       *raw = NULL;
    PGresult   *res;
    int64       h;
    int64       v;
    int64       leader_term;
    int64       highest;
    int64       held;
    int64       settled;

    local_history(&h, &v);
    if (pgbully_send_kv_reconcile(leader_peer, h, v, &leader_term) != PGB_RPC_OK ||
        leader_term != cur)
        return false;

    if (pgbully_fetch_kv_since(leader_peer, 0, &raw) != PGB_RPC_OK)
        return false;
    res = (PGresult *) raw;

    (void) take_store(res, cur, true, leader_peer->node_id, &highest);

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    PgbCtl->repl_received += PQntuples(res);
    LWLockRelease(PgbCtl->lock);
    PQclear(res);

    expire_pending();

    /*
     * This node now holds what the leader held, so it is synced as far as
     * the leader had settled.  A version it held only for rows just dropped
     * is no longer anything it holds: bring its counter back to what is
     * here, or it would look ahead of the leader.
     */
    settled = Max(highest, advertised);
    held = spi_max_version();
    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (PgbCtl->kv_version > Max(held, settled))
        PgbCtl->kv_version = Max(held, settled);
    if (PgbCtl->kv_synced > settled)
        PgbCtl->kv_synced = settled;
    LWLockRelease(PgbCtl->lock);

    raise_marks(0, settled, 0);
    defer_marks(Max(held, settled), settled, 0);
    deferred_marks.verified_term = Max(deferred_marks.verified_term, cur);

    return true;
}

/*
 * As leader, reconcile with the members before the first write of a term,
 * if no follower has had it done yet: this node's writes in its own term
 * would otherwise make its store the latest history whatever it held
 * before.  Runs rpc_kv_reconcile() on this node over the loopback
 * connection, in a transaction of its own.  If that fails the write goes
 * ahead; a follower's request reconciles later.
 */
static void
reconcile_before_write(void)
{
    PgbPeer     self;
    bool        found = false;
    int64       leader_term;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    if (PgbCtl->kv_leader_synced_term != PgbCtl->term)
    {
        for (i = 0; i < PgbCtl->npeers; i++)
        {
            if (PgbCtl->peers[i].in_use &&
                PgbCtl->peers[i].node_id == PgbCtl->my_node_id)
            {
                self = PgbCtl->peers[i];
                found = true;
                break;
            }
        }
    }
    LWLockRelease(PgbCtl->lock);

    if (found)
        (void) pgbully_send_kv_reconcile(&self, 0, 0, &leader_term);
}

/*
 * Pull whatever this node is missing from the leader.  Called before a read
 * on a follower that has seen the leader advertise a higher version, and, with
 * force set, by kv_sync(), which asks the leader whatever it last heard on a
 * heartbeat.  Caller must be inside SPI.  Silently does nothing if the leader is unreachable --
 * a stale answer beats an error, and the next read tries again.
 *
 * The rows land in the caller's transaction, so the marks in shared memory
 * are raised only when it commits; see defer_marks().
 */
static void
catch_up(bool force)
{
    PgbPeer     leader_peer;
    int64       from;
    int64       fetch_from;
    int64       advertised;
    int64       settled;
    int32       leader_id;
    bool        found = false;
    void       *raw = NULL;
    PGresult   *res;
    int         n;
    int         i;
    int64       highest = 0;
    int64       cur;
    bool        verified;
    bool        marker = false;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    leader_id = PgbCtl->leader_id;
    cur = PgbCtl->term;
    verified = (PgbCtl->kv_verified_term == cur ||
                deferred_marks.verified_term == cur);
    from = Max(PgbCtl->kv_synced, deferred_marks.synced);
    advertised = pgbully_advertised_current() ? PgbCtl->leader_kv_version : 0;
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
        return;

    /*
     * The first catch-up from a leader in a new term checks the whole store
     * against the leader's; see verify_with_leader().  Until that has
     * worked, nothing is taken from the leader: this node's store may be
     * the later history, which the leader has still to take.
     */
    if (!verified)
    {
        if (verify_with_leader(&leader_peer, cur, advertised))
            ereport(DEBUG1,
                    (errmsg("pgbully: checked the store against leader %d "
                            "in term " INT64_FORMAT, leader_id, cur)));
        return;
    }

    if (!force && advertised <= from)
        return;

    /*
     * Ask from below the oldest row held pending as well, so the answer
     * shows what became of each one: the leader's committed table either has
     * the write, or a newer one for the key, or neither.
     */
    fetch_from = from;
    {
        int64       oldest = oldest_pending();

        if (oldest > 0 && oldest - 1 < fetch_from)
            fetch_from = oldest - 1;
    }

    if (pgbully_fetch_kv_since(&leader_peer, fetch_from, &raw) != PGB_RPC_OK)
        return;

    res = (PGresult *) raw;
    n = PQntuples(res);

    /*
     * How far this node holds every version once the answer is applied.  The
     * leader we just asked had settled everything up to what it advertised
     * before we asked, so all of that is here now: a version missing from
     * the answer belonged to a key written again since, or to a write that
     * was rolled back.  Past that, only what the answer shows without a gap
     * counts; a missing version there may belong to a transaction still
     * open on the leader.  advertised is 0 when it did not come from this
     * leader in this term, and then only the answer counts.
     */
    settled = Max(from, advertised);

    for (i = 0; i < n; i++)
    {
        const char *key = PQgetvalue(res, i, 0);
        const char *value = PQgetisnull(res, i, 1) ? NULL : PQgetvalue(res, i, 1);
        bool        deleted = (PQgetvalue(res, i, 2)[0] == 't');
        int64       version = strtoll(PQgetvalue(res, i, 3), NULL, 10);
        int64       term = strtoll(PQgetvalue(res, i, 4), NULL, 10);

        /*
         * The leader reconciled its store with its peers since `from`: check
         * ours against it again.  The marker's version is not a row.
         */
        if (key[0] == '\0' && !deleted)
        {
            marker = true;
            if (version == settled + 1)
                settled = version;
        }
        /* The leader sends a reset it made since `from` first, as a marker. */
        else if (key[0] == '\0' && deleted)
        {
            if (!before_reset(version))
                apply_reset(version);
            /* Nothing older than a reset matters any more. */
            if (version > settled)
                settled = version;
        }
        else
        {
            if (!before_reset(version))
            {
                store_row(key, value, deleted, version, term);
                settle_pending(key, version);
            }
            if (version == settled + 1)
                settled = version;
        }
        if (version > highest)
            highest = version;
    }

    PQclear(res);

    expire_pending();

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    PgbCtl->repl_received += n;
    LWLockRelease(PgbCtl->lock);

    if (settled > from)
        raise_marks(0, settled, 0);
    defer_marks(highest, settled, 0);

    if (marker)
    {
        LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
        PgbCtl->kv_verified_term = 0;
        LWLockRelease(PgbCtl->lock);
        deferred_marks.verified_term = 0;
    }

    if (n > 0)
    {
        ereport(DEBUG1,
                (errmsg("pgbully: caught up %d key(s) from node %d",
                        n, leader_id)));
    }
}

/*
 * Offer this node's newer rows to a leader that is behind.
 *
 * The bully rule is "highest reachable id leads", not "most up to date node
 * leads", so a node that was down while the cluster kept writing can come
 * back, win the election on its id alone, and start serving a stale store.
 * Nothing pulls in that direction -- the leader never catches up from anyone
 * -- so without this those writes are simply lost.
 *
 * Every heartbeat carries the leader's version.  A follower that sees it is
 * ahead pushes what the leader is missing, stamped with the current term so
 * the leader accepts it.  Once the leader has caught up it advertises the
 * higher version and this stops firing.
 *
 * Runs in a background worker of its own, started by pgbully_kv_offer_start()
 * below, so that the leader's heartbeat does not wait for one round trip per
 * row.
 */
static void
kv_offer_to_leader(int32 leader_id, int64 leader_version)
{
    PgbPeer     leader_peer;
    int64       ours;
    int64       term;
    bool        found = false;
    uint64      i;
    int         rc;

    if (!pgbully_attach_shmem())
        return;

    /*
     * First, once per term, reconcile with the leader and make this node's
     * store match its; see verify_with_leader().  That leaves this node
     * ahead only by rows the leader really lacks.
     */
    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    found = (PgbCtl->kv_verified_term != PgbCtl->term);
    LWLockRelease(PgbCtl->lock);
    if (found)
    {
        SPI_connect();
        ensure_seeded();
        catch_up(true);
        SPI_finish();
        found = false;
    }

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    ours = PgbCtl->kv_version;
    term = PgbCtl->term;
    if (leader_id != PGBULLY_NO_LEADER && leader_id != PgbCtl->my_node_id)
    {
        int         p;

        for (p = 0; p < PgbCtl->npeers; p++)
        {
            if (PgbCtl->peers[p].in_use &&
                PgbCtl->peers[p].node_id == leader_id)
            {
                leader_peer = PgbCtl->peers[p];
                found = true;
                break;
            }
        }
    }
    LWLockRelease(PgbCtl->lock);

    if (!found || ours <= leader_version)
        return;

    SPI_connect();
    ensure_seeded();

    {
        Oid         types[1] = {INT8OID};
        Datum       args[1];

        args[0] = Int64GetDatum(leader_version);
        rc = SPI_execute_with_args(
            "SELECT key, value, deleted, version FROM pgbully.kv"
            " WHERE version > $1 ORDER BY version",
            1, types, args, NULL, true, 0);
    }

    /*
     * The leader drops anything that predates a reset it made, so offering a
     * row it reset away is wasted but harmless; see rpc_kv_apply().
     */
    if (rc == SPI_OK_SELECT && SPI_processed > 0)
    {
        uint64      n = SPI_processed;
        SPITupleTable *tt = SPI_tuptable;

        ereport(LOG,
                (errmsg("pgbully: leader %d is behind at version " INT64_FORMAT
                        ", offering " UINT64_FORMAT " row(s)",
                        leader_id, leader_version, n)));

        for (i = 0; i < n; i++)
        {
            char       *key = SPI_getvalue(tt->vals[i], tt->tupdesc, 1);
            char       *value = SPI_getvalue(tt->vals[i], tt->tupdesc, 2);
            char       *del = SPI_getvalue(tt->vals[i], tt->tupdesc, 3);
            char       *ver = SPI_getvalue(tt->vals[i], tt->tupdesc, 4);

            CHECK_FOR_INTERRUPTS();

            if (key == NULL || ver == NULL)
                continue;

            /* An unreachable leader would cost a timeout per row: stop. */
            if (pgbully_send_kv_apply(&leader_peer, key, value,
                                      del != NULL && del[0] == 't',
                                      strtoll(ver, NULL, 10), term) != PGB_RPC_OK)
                break;
        }
    }

    SPI_finish();
}

/*
 * What the heartbeat handler hands the offer worker, in bgw_extra.
 */
typedef struct KvOfferArgs
{
    Oid         dboid;
    Oid         roleid;
    int32       leader_id;
    int64       leader_version;
} KvOfferArgs;

/*
 * An offer worker that has not finished after this long is presumed lost,
 * and the next heartbeat may start another.  Offering a row twice is
 * harmless: the leader keeps the newer version of each key.
 */
#define KV_OFFER_STALE_MS   60000

/*
 * Start a background worker to offer the leader the rows it lacks, unless
 * one is already at it.  Called from the heartbeat handler, which returns at
 * once; the worker connects to the heartbeat's database as its role.
 */
void
pgbully_kv_offer_start(int32 leader_id, int64 leader_version)
{
    BackgroundWorker worker;
    KvOfferArgs args;
    TimestampTz now = GetCurrentTimestamp();

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (PgbCtl->kv_offer_running &&
        pgb_ts_diff_ms(PgbCtl->kv_offer_started, now) < KV_OFFER_STALE_MS)
    {
        LWLockRelease(PgbCtl->lock);
        return;
    }
    PgbCtl->kv_offer_running = true;
    PgbCtl->kv_offer_started = now;
    LWLockRelease(PgbCtl->lock);

    memset(&args, 0, sizeof(args));
    args.dboid = MyDatabaseId;
    args.roleid = GetUserId();
    args.leader_id = leader_id;
    args.leader_version = leader_version;

    memset(&worker, 0, sizeof(worker));
    worker.bgw_flags = BGWORKER_SHMEM_ACCESS |
        BGWORKER_BACKEND_DATABASE_CONNECTION;
    worker.bgw_start_time = BgWorkerStart_RecoveryFinished;
    worker.bgw_restart_time = BGW_NEVER_RESTART;
    snprintf(worker.bgw_library_name, BGW_MAXLEN, "pgbully");
    snprintf(worker.bgw_function_name, BGW_MAXLEN, "pgbully_kv_offer_main");
    snprintf(worker.bgw_name, BGW_MAXLEN, "pgbully key/value offer");
    snprintf(worker.bgw_type, BGW_MAXLEN, "pgbully");
    StaticAssertStmt(sizeof(KvOfferArgs) <= BGW_EXTRALEN,
                     "KvOfferArgs does not fit in bgw_extra");
    memcpy(worker.bgw_extra, &args, sizeof(args));

    if (!RegisterDynamicBackgroundWorker(&worker, NULL))
    {
        /* No free slot: the next heartbeat tries again. */
        LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
        PgbCtl->kv_offer_running = false;
        LWLockRelease(PgbCtl->lock);
        ereport(DEBUG1,
                (errmsg("pgbully: could not start a worker to offer rows to "
                        "leader %d", leader_id)));
    }
}

/* Let the next heartbeat start another offer, however this one ends. */
static void
kv_offer_exit(int code, Datum arg)
{
    LWLockReleaseAll();
    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    PgbCtl->kv_offer_running = false;
    LWLockRelease(PgbCtl->lock);
}

void
pgbully_kv_offer_main(Datum main_arg)
{
    KvOfferArgs args;

    memcpy(&args, MyBgworkerEntry->bgw_extra, sizeof(args));

    pqsignal(SIGTERM, die);
    BackgroundWorkerUnblockSignals();

    if (!pgbully_attach_shmem())
        return;
    before_shmem_exit(kv_offer_exit, (Datum) 0);

    BackgroundWorkerInitializeConnectionByOid(args.dboid, args.roleid, 0);

    SetCurrentStatementStartTimestamp();
    StartTransactionCommand();
    PushActiveSnapshot(GetTransactionSnapshot());
    kv_offer_to_leader(args.leader_id, args.leader_version);
    PopActiveSnapshot();
    CommitTransactionCommand();
}

/*
 * True if the current role may write pgbully.kv.
 *
 * The reads are granted to PUBLIC, but catching up writes the rows it pulls
 * into the table, which an ordinary role may not do.  Such a caller gets the
 * local copy, stale by however far this node has fallen behind, rather than
 * a permission error; the next privileged read, or the leader's next write,
 * brings the node up to date.
 */
static bool
may_write_store(void)
{
    Oid         kv = get_relname_relid("kv", get_namespace_oid("pgbully", true));

    if (!OidIsValid(kv))
        return false;
    return pg_class_aclcheck(kv, GetUserId(),
                             ACL_INSERT | ACL_UPDATE | ACL_DELETE) == ACLCHECK_OK;
}

/* Run catch_up() before a read, when this node is a follower that is behind. */
static void
freshen(void)
{
    bool        behind;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    behind = (PgbCtl->state != PGB_LEADER &&
              pgbully_advertised_current() &&
              (PgbCtl->leader_kv_version > Max(PgbCtl->kv_synced,
                                               deferred_marks.synced) ||
               (PgbCtl->kv_verified_term != PgbCtl->term &&
                deferred_marks.verified_term != PgbCtl->term)));
    LWLockRelease(PgbCtl->lock);

    /*
     * Catching up writes to the table, which a read-only transaction -- on a
     * hot standby too -- may not do.  Answer from the local copy instead;
     * the next read-write read, or the leader's next write, catches up.
     *
     * Where it can, the pull runs in a transaction of its own, so that the
     * reader neither holds locks on the rows it pulled nor takes them away
     * by rolling back.  Otherwise it runs in the reader's transaction, and
     * the marks follow its outcome; see defer_marks().
     */
    if (behind && !XactReadOnly && may_write_store() &&
        !pgbully_catch_up_on_self(false))
        catch_up(false);
}

static void
bump(int64 *counter)
{
    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    (*counter)++;
    LWLockRelease(PgbCtl->lock);
}

/* -------------------------------------------------------------------------
 * Writes -- leader only
 * ------------------------------------------------------------------------- */

/*
 * Write one row on the leader and hold it on a majority: the body of kv_put()
 * and kv_delete().  For a delete, value is NULL and the key must be live, or
 * nothing is written and the result is false.  Returns the result, setting
 * *isnull when it is NULL; see "Holding a write on a majority" above for what
 * each answer means.
 *
 * The row is written in an internal subtransaction, so that a rejected write
 * can be undone without failing the caller's transaction.
 */
static bool
write_replicated(PgbCmdType type, const char *key, const char *value,
                 bool deleted, bool *isnull)
{
    MemoryContext oldcxt = CurrentMemoryContext;
    ResourceOwner oldowner = CurrentResourceOwner;
    int64       term;
    int64       cmd;
    int64       higher = 0;
    volatile bool existed = true;
    volatile StageOutcome outcome = STAGE_CONFIRMED;
    PendingPush *volatile pp = NULL;

    *isnull = false;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    term = PgbCtl->term;
    LWLockRelease(PgbCtl->lock);

    reconcile_before_write();

    cmd = pgbully_command_begin(type, 0, key);

    BeginInternalSubTransaction(NULL);
    MemoryContextSwitchTo(oldcxt);

    PG_TRY();
    {
        int64       version = 0;

        SPI_connect();
        purge_old_pending(term);

        if (deleted)
        {
            Oid         types[1] = {TEXTOID};
            Datum       values[1];
            int         rc;

            values[0] = CStringGetTextDatum(key);
            rc = SPI_execute_with_args(
                "SELECT 1 FROM pgbully.kv WHERE key = $1 AND NOT deleted",
                1, types, values, NULL, false, 1);
            existed = (rc == SPI_OK_SELECT && SPI_processed == 1);
        }

        /*
         * A delete writes a tombstone, not a DELETE: the row has to reach the
         * peers, and a missing row cannot be replicated.  kv_compact() clears
         * them later.
         */
        if (existed)
        {
            version = next_version();
            store_row(key, value, deleted, version, term);
        }
        SPI_finish();

        if (existed)
        {
            pp = queue_push(key, value, deleted, version, term, cmd);
            outcome = stage_write(pp, &higher);
        }

        if (outcome == STAGE_REJECTED)
            RollbackAndReleaseCurrentSubTransaction();
        else
            ReleaseCurrentSubTransaction();
        MemoryContextSwitchTo(oldcxt);
        CurrentResourceOwner = oldowner;
    }
    PG_CATCH();
    {
        ErrorData  *edata;

        MemoryContextSwitchTo(oldcxt);
        edata = CopyErrorData();
        FlushErrorState();

        RollbackAndReleaseCurrentSubTransaction();
        MemoryContextSwitchTo(oldcxt);
        CurrentResourceOwner = oldowner;

        pgbully_command_finish(cmd, PGB_CMD_FAILED, edata->message);
        ReThrowError(edata);
    }
    PG_END_TRY();

    if (!existed)
    {
        pgbully_command_finish(cmd, PGB_CMD_FAILED, "key does not exist");
        return false;
    }

    switch (outcome)
    {
        case STAGE_CONFIRMED:
            bump(deleted ? &PgbCtl->kv_deletes : &PgbCtl->kv_puts);
            /* Proposed until the transaction commits; see send_pending(). */
            pgbully_command_report(cmd, PGB_CMD_PROPOSED, NULL,
                                   pp->version, pp->acked, pp->needed);
            return true;

        case STAGE_UNCONFIRMED:
            {
                char        msg[PGBULLY_CMD_ERROR_LEN];

                bump(deleted ? &PgbCtl->kv_deletes : &PgbCtl->kv_puts);
                snprintf(msg, sizeof(msg),
                         "not confirmed by a majority within %d ms: held on "
                         "%d of %d required nodes",
                         pgbully_kv_write_timeout_ms, pp->acked, pp->needed);
                pgbully_command_report(cmd, PGB_CMD_PROPOSED, msg,
                                       pp->version, pp->acked, pp->needed);
                *isnull = true;
                return false;
            }

        case STAGE_REJECTED:
            {
                char        msg[PGBULLY_CMD_ERROR_LEN];

                snprintf(msg, sizeof(msg),
                         "rejected: a peer is at term " INT64_FORMAT
                         ", newer than this leader's term " INT64_FORMAT,
                         higher, term);
                pgbully_command_report(cmd, PGB_CMD_FAILED, msg,
                                       pp->version, pp->acked, pp->needed);
                ereport(WARNING,
                        (errmsg("pgbully: key/value write rejected"),
                         errdetail("A peer is at term " INT64_FORMAT
                                   ", newer than this node's term " INT64_FORMAT
                                   ", so this node no longer leads.",
                                   higher, term)));
                return false;
            }
    }
    return false;               /* keep the compiler quiet */
}

/* kv_put(key, value) -> boolean, NULL when not confirmed in time */
Datum
pgbully_kv_put(PG_FUNCTION_ARGS)
{
    char       *key;
    char       *value = NULL;
    bool        result;
    bool        isnull;

    require_shmem();

    if (PG_ARGISNULL(0))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("key must not be null")));

    require_leader("store a key");

    key = text_to_cstring(PG_GETARG_TEXT_PP(0));
    if (key[0] == '\0')
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("key must not be empty")));

    if (!PG_ARGISNULL(1))
        value = text_to_cstring(PG_GETARG_TEXT_PP(1));

    result = write_replicated(PGB_CMD_KV_PUT, key, value, false, &isnull);
    if (isnull)
        PG_RETURN_NULL();
    PG_RETURN_BOOL(result);
}

/*
 * kv_delete(key) -> boolean : false if the key did not exist, NULL when not
 * confirmed in time
 */
Datum
pgbully_kv_delete(PG_FUNCTION_ARGS)
{
    char       *key;
    bool        result;
    bool        isnull;

    require_shmem();

    if (PG_ARGISNULL(0))
        PG_RETURN_BOOL(false);

    require_leader("delete a key");

    key = text_to_cstring(PG_GETARG_TEXT_PP(0));

    result = write_replicated(PGB_CMD_KV_DELETE, key, NULL, true, &isnull);
    if (isnull)
        PG_RETURN_NULL();
    PG_RETURN_BOOL(result);
}

/*
 * kv_compact() -> boolean
 *
 * Drop tombstones, which is what keeps a delete-heavy store from growing
 * forever.  Only rows strictly below the current version go, so the version
 * the table reports never moves backwards.
 */
Datum
pgbully_kv_compact(PG_FUNCTION_ARGS)
{
    int64       upto;
    Oid         types[1] = {INT8OID};
    Datum       values[1];
    volatile uint64 removed = 0;
    int64       cmd;
    MemoryContext caller_cxt = CurrentMemoryContext;

    require_shmem();
    require_leader("compact the store");

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    upto = PgbCtl->kv_version;
    LWLockRelease(PgbCtl->lock);

    values[0] = Int64GetDatum(upto);

    cmd = pgbully_command_begin(PGB_CMD_KV_COMPACT, 0, NULL);
    PG_TRY();
    {
        int         rc;

        SPI_connect();
        rc = SPI_execute_with_args("WITH d AS (DELETE FROM pgbully.kv"
                                   "            WHERE deleted AND version < $1"
                                   "            RETURNING version)"
                                   " SELECT count(*), coalesce(max(version), 0) FROM d",
                                   1, types, values, NULL, false, 0);
        if (rc == SPI_OK_SELECT && SPI_processed == 1)
        {
            bool        isnull;
            int64       highest;

            removed = (uint64) DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                                           SPI_tuptable->tupdesc,
                                                           1, &isnull));
            highest = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                                  SPI_tuptable->tupdesc,
                                                  2, &isnull));
            /* The versions go with the rows; keep the highest. */
            if (highest > 0)
                raise_high_water(highest);
        }
        SPI_finish();
    }
    PG_CATCH();
    {
        pgbully_command_fail_from_error(cmd, caller_cxt);
        PG_RE_THROW();
    }
    PG_END_TRY();
    pgbully_command_finish(cmd, PGB_CMD_APPLIED, NULL);

    ereport(NOTICE,
            (errmsg("pgbully: compacted " UINT64_FORMAT " tombstone(s)",
                    removed),
             errhint("A peer that has not caught up past version "
                     INT64_FORMAT " will not learn of those deletions.",
                     upto)));

    PG_RETURN_BOOL(true);
}

/*
 * kv_reset() -> boolean : empty the store on this node and every reachable
 * peer.  Deliberately blunt, and superuser-only through the SQL grants.
 */
Datum
pgbully_kv_reset(PG_FUNCTION_ARGS)
{
    int64       version;
    int64       term;
    int64       cmd;
    MemoryContext caller_cxt = CurrentMemoryContext;

    require_shmem();
    require_leader("reset the store");
    reconcile_before_write();

    cmd = pgbully_command_begin(PGB_CMD_KV_RESET, 0, NULL);
    PG_TRY();
    {
        SPI_connect();
        /* A new version, so followers see a change and never a rewind. */
        version = next_version();
        apply_reset(version);
        SPI_finish();
    }
    PG_CATCH();
    {
        pgbully_command_fail_from_error(cmd, caller_cxt);
        PG_RE_THROW();
    }
    PG_END_TRY();

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    term = PgbCtl->term;
    LWLockRelease(PgbCtl->lock);

    /*
     * An empty key is the agreed "drop everything" marker.  It has to carry
     * the current term and the bumped version, or the peer fences it out
     * exactly as it would a deposed leader's write.
     */
    queue_push("", NULL, true, version, term, 0);

    pgbully_command_finish(cmd, PGB_CMD_APPLIED, NULL);
    PG_RETURN_BOOL(true);
}

/* -------------------------------------------------------------------------
 * Local writes -- any node, never replicated
 * ------------------------------------------------------------------------- */

/*
 * kv_put_local(key, value) -> boolean
 *
 * Change this node's copy of a key without involving the leader or any peer.
 * The row keeps the version it had (0 for a new key), so it takes no place
 * in replication: the next write of the same key from the leader replaces
 * it, and kv_reset() clears it.  Meant for repairing a single node by hand.
 */
Datum
pgbully_kv_put_local(PG_FUNCTION_ARGS)
{
    Oid         types[2] = {TEXTOID, TEXTOID};
    Datum       values[2];
    char       *key;
    int         rc;

    require_shmem();

    key = text_to_cstring(PG_GETARG_TEXT_PP(0));
    if (key[0] == '\0')
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("key must not be empty")));

    values[0] = PG_GETARG_DATUM(0);
    values[1] = PG_GETARG_DATUM(1);

    SPI_connect();
    ensure_seeded();
    rc = SPI_execute_with_args(
        "INSERT INTO pgbully.kv AS k (key, value, deleted, version, term, updated_at)"
        " VALUES ($1, $2, false, 0, 0, now())"
        " ON CONFLICT (key) DO UPDATE"
        "    SET value = excluded.value,"
        "        deleted = false,"
        "        updated_at = excluded.updated_at",
        2, types, values, NULL, false, 0);
    SPI_finish();

    if (rc != SPI_OK_INSERT)
        ereport(ERROR,
                (errcode(ERRCODE_INTERNAL_ERROR),
                 errmsg("pgbully: could not store key \"%s\"", key)));

    bump(&PgbCtl->kv_puts);
    PG_RETURN_BOOL(true);
}

/*
 * kv_delete_local(key) -> boolean : true if the key was live on this node
 *
 * Remove this node's copy of a key outright -- no tombstone, since nothing
 * is replicated -- without involving the leader or any peer.
 */
Datum
pgbully_kv_delete_local(PG_FUNCTION_ARGS)
{
    Oid         types[1] = {TEXTOID};
    Datum       values[1];
    bool        existed = false;
    int         rc;

    require_shmem();

    values[0] = PG_GETARG_DATUM(0);

    SPI_connect();
    ensure_seeded();
    rc = SPI_execute_with_args(
        "DELETE FROM pgbully.kv WHERE key = $1 RETURNING NOT deleted, version",
        1, types, values, NULL, false, 0);
    if (rc == SPI_OK_DELETE_RETURNING && SPI_processed == 1)
    {
        bool        isnull;
        int64       version;

        existed = DatumGetBool(SPI_getbinval(SPI_tuptable->vals[0],
                                             SPI_tuptable->tupdesc, 1, &isnull));
        version = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                              SPI_tuptable->tupdesc, 2, &isnull));
        /* The row's version goes with it; keep it as the high-water mark. */
        if (version > 0)
            raise_high_water(version);
    }
    SPI_finish();

    if (existed)
        bump(&PgbCtl->kv_deletes);
    PG_RETURN_BOOL(existed);
}

/* -------------------------------------------------------------------------
 * Reads -- any node
 * ------------------------------------------------------------------------- */

/* kv_get(key) -> text, NULL if absent */
Datum
pgbully_kv_get(PG_FUNCTION_ARGS)
{
    Oid         types[1] = {TEXTOID};
    Datum       values[1];
    char       *result = NULL;
    MemoryContext caller_cxt = CurrentMemoryContext;
    int         rc;

    require_shmem();

    if (PG_ARGISNULL(0))
        PG_RETURN_NULL();

    SPI_connect();
    ensure_seeded();
    freshen();

    /*
     * Not read_only: freshen() may just have inserted rows, and a read-only
     * SPI query reuses the snapshot taken before them, so it would not see
     * them.  A read-write one advances the command counter first.
     */
    values[0] = PG_GETARG_DATUM(0);
    rc = SPI_execute_with_args(
        "SELECT value FROM pgbully.kv WHERE key = $1 AND NOT deleted",
        1, types, values, NULL, false, 1);

    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        bool        isnull;
        Datum       d = SPI_getbinval(SPI_tuptable->vals[0],
                                      SPI_tuptable->tupdesc, 1, &isnull);

        /*
         * SPI_finish() frees everything allocated while connected, so the
         * value has to be copied into the caller's context to survive it.
         */
        if (!isnull)
        {
            MemoryContext spi_cxt = MemoryContextSwitchTo(caller_cxt);

            result = text_to_cstring(DatumGetTextPP(d));
            MemoryContextSwitchTo(spi_cxt);
        }
    }

    SPI_finish();
    bump(&PgbCtl->kv_gets);

    if (result == NULL)
        PG_RETURN_NULL();
    PG_RETURN_TEXT_P(cstring_to_text(result));
}

/* kv_exists(key) -> boolean */
Datum
pgbully_kv_exists(PG_FUNCTION_ARGS)
{
    Oid         types[1] = {TEXTOID};
    Datum       values[1];
    bool        found;
    int         rc;

    require_shmem();

    if (PG_ARGISNULL(0))
        PG_RETURN_BOOL(false);

    SPI_connect();
    ensure_seeded();
    freshen();

    /* Not read_only, so the rows freshen() inserted are visible. */
    values[0] = PG_GETARG_DATUM(0);
    rc = SPI_execute_with_args(
        "SELECT 1 FROM pgbully.kv WHERE key = $1 AND NOT deleted",
        1, types, values, NULL, false, 1);
    found = (rc == SPI_OK_SELECT && SPI_processed == 1);

    SPI_finish();
    bump(&PgbCtl->kv_gets);

    PG_RETURN_BOOL(found);
}

/* kv_list_keys() -> text : a JSON array of the live keys, in order */
Datum
pgbully_kv_list_keys(PG_FUNCTION_ARGS)
{
    StringInfoData buf;
    uint64      i;
    int         rc;

    require_shmem();

    /*
     * The result outlives SPI_finish(), so allocate it before connecting.
     * Growing the buffer later keeps it in this context, since repalloc()
     * never moves a chunk to another one.
     */
    initStringInfo(&buf);
    appendStringInfoChar(&buf, '[');

    SPI_connect();
    ensure_seeded();
    freshen();

    /* Not read_only, so the rows freshen() inserted are visible. */
    rc = SPI_execute("SELECT key FROM pgbully.kv"
                     " WHERE NOT deleted ORDER BY key", false, 0);

    if (rc == SPI_OK_SELECT)
    {
        for (i = 0; i < SPI_processed; i++)
        {
            char       *k = SPI_getvalue(SPI_tuptable->vals[i],
                                         SPI_tuptable->tupdesc, 1);

            if (i > 0)
                appendStringInfoChar(&buf, ',');
            escape_json(&buf, k ? k : "");
        }
    }

    appendStringInfoChar(&buf, ']');
    SPI_finish();

    PG_RETURN_TEXT_P(cstring_to_text(buf.data));
}

/*
 * kv_get_stats() -> one row, returned as a set.
 *
 * last_applied_index is the store's version counter: the same number the
 * leader advertises on its heartbeats.
 */
Datum
pgbully_kv_get_stats(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    Datum       values[8];
    bool        nulls[8];
    int64       active = 0;
    int64       tombstones = 0;
    PgbShared   snap;
    int         rc;

    require_shmem();

    InitMaterializedSRF(fcinfo, 0);

    SPI_connect();
    ensure_seeded();
    rc = SPI_execute("SELECT count(*) FILTER (WHERE NOT deleted),"
                     "       count(*) FILTER (WHERE deleted)"
                     " FROM pgbully.kv", true, 1);
    if (rc == SPI_OK_SELECT && SPI_processed == 1)
    {
        bool        isnull;

        active = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                             SPI_tuptable->tupdesc, 1, &isnull));
        tombstones = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
                                                 SPI_tuptable->tupdesc, 2, &isnull));
    }
    SPI_finish();

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    snap = *PgbCtl;
    LWLockRelease(PgbCtl->lock);

    memset(nulls, 0, sizeof(nulls));
    values[0] = Int32GetDatum((int32) (active + tombstones));
    values[1] = Int64GetDatum(snap.kv_puts + snap.kv_deletes + snap.kv_gets);
    values[2] = Int64GetDatum(snap.kv_version);
    values[3] = Int64GetDatum(snap.kv_puts);
    values[4] = Int64GetDatum(snap.kv_deletes);
    values[5] = Int64GetDatum(snap.kv_gets);
    values[6] = Int32GetDatum((int32) active);
    values[7] = Int32GetDatum((int32) tombstones);

    tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);

    return (Datum) 0;
}

/*
 * kv_sync() -> bigint
 *
 * Pull from the leader now rather than waiting for the next read, and report
 * the version this node ends up at.  Useful after a node rejoins, and in
 * tests.
 */
Datum
pgbully_kv_sync(PG_FUNCTION_ARGS)
{
    int64       v;

    require_shmem();

    SPI_connect();
    ensure_seeded();
    catch_up(true);
    SPI_finish();

    /* Counting what this transaction pulled, which it publishes at commit. */
    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    v = Max(PgbCtl->kv_version, deferred_marks.version);
    LWLockRelease(PgbCtl->lock);

    PG_RETURN_INT64(v);
}

/* -------------------------------------------------------------------------
 * Inbound replication
 * ------------------------------------------------------------------------- */

/*
 * rpc_kv_apply(key, value, deleted, version, term) -> bigint
 *
 * The leader pushing one row.  Returns the version this node holds after the
 * call, so the sender can see whether it was taken.
 *
 * A row from a stale term is refused: a deposed leader must not be able to
 * write through a node that has already moved on.  So is a row from a sender
 * that is not a member, whatever its term.
 */
Datum
pgbully_rpc_kv_apply(PG_FUNCTION_ARGS)
{
    char       *key;
    char       *value = NULL;
    bool        deleted;
    int64       version;
    int64       term;
    int64       our_term;
    int64       now_at;
    int32       sender_id = (PG_NARGS() > 5 && !PG_ARGISNULL(5)) ? PG_GETARG_INT32(5) : 0;
    bool        refused;

    require_shmem();

    /*
     * Only the value may be NULL -- a tombstone carries none -- so the
     * function cannot be declared STRICT and has to check the rest itself.
     */
    if (PG_ARGISNULL(0) || PG_ARGISNULL(2) || PG_ARGISNULL(3) || PG_ARGISNULL(4))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("key, deleted, version and term must not be null")));

    key = text_to_cstring(PG_GETARG_TEXT_PP(0));
    if (!PG_ARGISNULL(1))
        value = text_to_cstring(PG_GETARG_TEXT_PP(1));
    deleted = PG_GETARG_BOOL(2);
    version = PG_GETARG_INT64(3);
    term = PG_GETARG_INT64(4);
    refused = pgbully_sender_refused(sender_id, "a key/value row");

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    our_term = PgbCtl->term;
    PgbCtl->repl_received++;
    if (refused || term < our_term)
        PgbCtl->repl_rejected++;
    LWLockRelease(PgbCtl->lock);

    if (refused || term < our_term)
    {
        ereport(DEBUG1,
                (errmsg("pgbully: ignoring key \"%s\" from term "
                        INT64_FORMAT ", we are at " INT64_FORMAT,
                        key, term, our_term)));
        LWLockAcquire(PgbCtl->lock, LW_SHARED);
        now_at = PgbCtl->kv_version;
        LWLockRelease(PgbCtl->lock);
        PG_RETURN_INT64(now_at);
    }

    SPI_connect();
    ensure_seeded();

    /*
     * A row at or below the last reset is from before it: a peer that missed
     * the reset offering back what the reset dropped.  Taking it would undo
     * the reset.
     */
    if (before_reset(version))
    {
        SPI_finish();
        LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
        PgbCtl->repl_rejected++;
        now_at = PgbCtl->kv_version;
        LWLockRelease(PgbCtl->lock);
        PG_RETURN_INT64(now_at);
    }

    /* The empty key is kv_reset()'s "drop everything" marker. */
    if (key[0] == '\0' && deleted)
        apply_reset(version);
    else
    {
        store_row(key, value, deleted, version, term);
        note_applied(version, false);
        settle_pending(key, version);
    }
    SPI_finish();

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    now_at = PgbCtl->kv_version;
    LWLockRelease(PgbCtl->lock);

    PG_RETURN_INT64(now_at);
}

/*
 * rpc_kv_since(from_version) -> setof (key, value, deleted, version, term)
 *
 * Everything this node has applied after from_version, for a peer that is
 * catching up or a leader reconciling.  Two kinds of marker, with an empty
 * key, come with the rows: a reset (deleted), and the version at which this
 * node, as leader, last changed its store reconciling (not deleted).
 */
Datum
pgbully_rpc_kv_since(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    int64       from = PG_GETARG_INT64(0);
    Oid         types[2] = {INT8OID, INT8OID};
    Datum       args[2];
    uint64      i;
    int         rc;

    require_shmem();

    InitMaterializedSRF(fcinfo, 0);

    args[0] = Int64GetDatum(from);
    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    args[1] = Int64GetDatum(PgbCtl->kv_reconciled_version);
    LWLockRelease(PgbCtl->lock);

    SPI_connect();
    ensure_seeded();
    /*
     * A reset made since `from` goes first, as the same empty-key marker a
     * live push carries, so a peer that missed it drops its stale rows before
     * taking the newer ones.  Every row still here is newer than the reset.
     */
    rc = SPI_execute_with_args(
        "SELECT '', NULL::text, true, reset_version, 0::bigint FROM pgbully.kv_state"
        " WHERE reset_version > $1"
        " UNION ALL "
        "SELECT '', NULL::text, false, $2, 0::bigint WHERE $2 > $1"
        " UNION ALL "
        "SELECT key, value, deleted, version, term FROM pgbully.kv"
        " WHERE version > $1"
        " ORDER BY 4",
        2, types, args, NULL, true, 0);

    if (rc == SPI_OK_SELECT)
    {
        for (i = 0; i < SPI_processed; i++)
        {
            HeapTuple   tup = SPI_tuptable->vals[i];
            TupleDesc   desc = SPI_tuptable->tupdesc;
            Datum       values[5];
            bool        nulls[5];
            bool        isnull;
            int         c;

            for (c = 0; c < 5; c++)
            {
                Datum       d = SPI_getbinval(tup, desc, c + 1, &isnull);

                nulls[c] = isnull;
                values[c] = isnull ? (Datum) 0 : d;
            }

            /*
             * The tuplestore outlives SPI_finish(), so the text Datums have
             * to be copied out of the SPI context first.
             */
            if (!nulls[0])
                values[0] = PointerGetDatum(PG_DETOAST_DATUM_COPY(values[0]));
            if (!nulls[1])
                values[1] = PointerGetDatum(PG_DETOAST_DATUM_COPY(values[1]));

            tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc,
                                 values, nulls);
        }
    }

    SPI_finish();

    return (Datum) 0;
}

/*
 * rpc_kv_reconcile(history_term, version, sender_id) -> bigint
 *
 * A follower asking the leader, at the start of a term, to bring the
 * members' stores into its own before the follower takes the leader's; see
 * "Reconciling after a change of leader" above.  Done once per term, and
 * again when the caller's history (history_term, version) is later than
 * the leader's: a member that was out of reach the first time.  Runs in the
 * call's own transaction.  Returns the leader's term, or NULL if this node
 * does not lead or the sender is not a member.
 */
Datum
pgbully_rpc_kv_reconcile(PG_FUNCTION_ARGS)
{
    int64       caller_h = PG_GETARG_INT64(0);
    int64       caller_v = PG_GETARG_INT64(1);
    int32       sender_id = (PG_NARGS() > 2) ? PG_GETARG_INT32(2) : 0;
    PgbPeer     peers[PGBULLY_MAX_NODES];
    int         npeers;
    int32       my_id;
    int64       cur;
    int64       synced_term;
    LOCKTAG     tag;

    require_shmem();

    if (pgbully_sender_refused(sender_id, "a reconcile request") || !is_leader())
        PG_RETURN_NULL();

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    cur = PgbCtl->term;
    my_id = PgbCtl->my_node_id;
    npeers = PgbCtl->npeers;
    memcpy(peers, PgbCtl->peers, sizeof(PgbPeer) * npeers);
    LWLockRelease(PgbCtl->lock);

    /*
     * One at a time, and held until this transaction commits, so that the
     * next caller sees the store as this one leaves it.
     */
    SET_LOCKTAG_ADVISORY(tag, MyDatabaseId, KV_RECONCILE_KEY1,
                         KV_RECONCILE_KEY2, 2);
    (void) LockAcquire(&tag, ExclusiveLock, false, false);

    {
        int64       h;
        int64       v;
        char        timeout[64];

        SPI_connect();
        ensure_seeded();

        /*
         * The caller may be this node's own backend, holding locks on rows
         * this would change and waiting for the answer.  Give up rather
         * than wait for them forever.
         */
        snprintf(timeout, sizeof(timeout), "SET LOCAL lock_timeout = %d",
                 Max(pgbully_connect_timeout_ms, 1));
        SPI_execute(timeout, false, 0);

        local_history(&h, &v);

        LWLockAcquire(PgbCtl->lock, LW_SHARED);
        synced_term = PgbCtl->kv_leader_synced_term;
        LWLockRelease(PgbCtl->lock);

        if (synced_term != cur || history_later(caller_h, caller_v, h, v))
        {
            PGresult   *res[PGBULLY_MAX_NODES];
            int64       ph[PGBULLY_MAX_NODES];
            int64       pv[PGBULLY_MAX_NODES];
            int         best = -1;
            int64       final_h = h;
            bool        changed = false;
            int64       highest = 0;
            int         i;

            /*
             * Fetch every member that answered the last heartbeat, and the
             * caller, which plainly can be reached.  Waiting out a dead
             * member's connection timeout would hold up the caller.
             */
            for (i = 0; i < npeers; i++)
            {
                void       *raw = NULL;

                res[i] = NULL;
                if (!peers[i].in_use || peers[i].node_id == my_id ||
                    (!peers[i].reachable && peers[i].node_id != sender_id))
                    continue;
                CHECK_FOR_INTERRUPTS();
                if (pgbully_fetch_kv_since(&peers[i], 0, &raw) != PGB_RPC_OK)
                    continue;
                res[i] = (PGresult *) raw;
                fetched_history(res[i], &ph[i], &pv[i]);
                if (best < 0 || history_later(ph[i], pv[i], ph[best], pv[best]))
                    best = i;
            }

            /* A member with a later history: its store becomes ours. */
            if (best >= 0 && ph[best] > h)
            {
                int64       top;

                ereport(LOG,
                        (errmsg("pgbully: taking the store of node %d, written "
                                "up to term " INT64_FORMAT ", over this node's, "
                                "written up to term " INT64_FORMAT,
                                peers[best].node_id, ph[best], h)));
                changed |= take_store(res[best], cur, true,
                                      peers[best].node_id, &top);
                highest = Max(highest, top);
                final_h = ph[best];
            }

            /* Members with the same history may hold rows we lack. */
            for (i = 0; i < npeers; i++)
            {
                int64       top;

                if (res[i] == NULL)
                    continue;
                if (ph[i] == final_h && !(i == best && final_h != h))
                {
                    changed |= take_store(res[i], cur, false,
                                          peers[i].node_id, &top);
                    highest = Max(highest, top);
                }
                PQclear(res[i]);
            }

            /*
             * The leader numbers the writes, so its counter must pass every
             * version it now holds.  Its own versions have no holes.
             */
            if (highest > 0)
                note_applied(highest, true);

            LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
            PgbCtl->kv_leader_synced_term = cur;
            LWLockRelease(PgbCtl->lock);

            /* Tell the followers that checked already to check again. */
            if (changed)
            {
                int64       marker = next_version();

                LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
                PgbCtl->kv_reconciled_version = marker;
                LWLockRelease(PgbCtl->lock);
            }
        }
        SPI_finish();
    }

    PG_RETURN_INT64(cur);
}

/*
 * rpc_kv_stage(key, value, deleted, version, term) -> bigint
 *
 * The leader asking this node to hold a write it has not committed yet.  The
 * row goes into pgbully.kv_pending, where no read sees it, until the leader's
 * commit pushes it with rpc_kv_apply() or its rollback discards it with
 * rpc_kv_discard().  See catch_up() for when neither arrives.
 *
 * Returns this node's term.  A term above the sender's means the row was
 * refused: the sender is no longer the leader.  NULL means the row was
 * refused for predating a reset this node has applied, or because the sender
 * is not a member.
 */
Datum
pgbully_rpc_kv_stage(PG_FUNCTION_ARGS)
{
    Oid         types[5] = {TEXTOID, TEXTOID, BOOLOID, INT8OID, INT8OID};
    Datum       values[5];
    char        nulls[5] = {' ', ' ', ' ', ' ', ' '};
    char       *key;
    int64       version;
    int64       term;
    int64       our_term;

    require_shmem();

    if (PG_ARGISNULL(0) || PG_ARGISNULL(2) || PG_ARGISNULL(3) || PG_ARGISNULL(4))
        ereport(ERROR,
                (errcode(ERRCODE_NULL_VALUE_NOT_ALLOWED),
                 errmsg("key, deleted, version and term must not be null")));

    key = text_to_cstring(PG_GETARG_TEXT_PP(0));
    version = PG_GETARG_INT64(3);
    term = PG_GETARG_INT64(4);

    if (PG_NARGS() > 5 && !PG_ARGISNULL(5) &&
        pgbully_sender_refused(PG_GETARG_INT32(5), "a staged key/value row"))
        PG_RETURN_NULL();

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    our_term = PgbCtl->term;
    LWLockRelease(PgbCtl->lock);

    if (term < our_term)
        PG_RETURN_INT64(our_term);
    if (key[0] == '\0')
        PG_RETURN_NULL();

    SPI_connect();
    ensure_seeded();

    if (before_reset(version))
    {
        SPI_finish();
        PG_RETURN_NULL();
    }

    values[0] = PG_GETARG_DATUM(0);
    if (PG_ARGISNULL(1))
    {
        values[1] = (Datum) 0;
        nulls[1] = 'n';
    }
    else
        values[1] = PG_GETARG_DATUM(1);
    values[2] = PG_GETARG_DATUM(2);
    values[3] = PG_GETARG_DATUM(3);
    values[4] = PG_GETARG_DATUM(4);

    /*
     * Nothing to hold if the write, or a newer one for the key, is already
     * visible here: the commit's push can overtake a slow stage call.
     */
    SPI_execute_with_args(
        "INSERT INTO pgbully.kv_pending (key, value, deleted, version, term)"
        " SELECT $1, $2, $3, $4, $5"
        "  WHERE NOT EXISTS (SELECT 1 FROM pgbully.kv"
        "                     WHERE key = $1 AND version >= $4)"
        " ON CONFLICT (key, version) DO NOTHING",
        5, types, values, nulls, false, 0);
    SPI_finish();

    PG_RETURN_INT64(our_term);
}

/*
 * rpc_kv_discard(key, version, sender_id) -> boolean
 *
 * The leader rolled back a write this node was holding.  True if it was here.
 * A sender that is not a member is refused.
 */
Datum
pgbully_rpc_kv_discard(PG_FUNCTION_ARGS)
{
    Oid         types[2] = {TEXTOID, INT8OID};
    Datum       values[2];
    bool        found;

    require_shmem();

    if (PG_NARGS() > 2 &&
        pgbully_sender_refused(PG_GETARG_INT32(2), "a discard"))
        PG_RETURN_BOOL(false);

    values[0] = PG_GETARG_DATUM(0);
    values[1] = PG_GETARG_DATUM(1);

    SPI_connect();
    SPI_execute_with_args("DELETE FROM pgbully.kv_pending"
                          " WHERE key = $1 AND version = $2",
                          2, types, values, NULL, false, 0);
    found = (SPI_processed > 0);
    SPI_finish();

    PG_RETURN_BOOL(found);
}
