/*-------------------------------------------------------------------------
 *
 * transport.c
 *      Peer-to-peer message transport for pgBully, over libpq.
 *
 * Each message is delivered as a SQL function call on the receiving node:
 *
 *      ELECTION     -> SELECT pgbully.rpc_election($1)      ($1 = sender id)
 *      COORDINATOR  -> SELECT pgbully.rpc_coordinator($1,$2)(id, term)
 *      HEARTBEAT    -> SELECT pgbully.rpc_heartbeat(...)    (id, term, versions)
 *      MEMBERSHIP   -> SELECT pgbully.rpc_membership_apply(...) / rpc_membership()
 *      PING         -> SELECT pgbully.rpc_ping()
 *
 * Connections are cached per node id for the lifetime of the worker and
 * lazily re-established after a failure.  All calls are bounded by
 * connect_timeout (during connection) and statement_timeout (during the
 * call) so a dead or hung peer cannot wedge the worker.
 *
 * This file is only ever exercised from the single background worker, so the
 * connection cache needs no locking.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <poll.h>

#include "access/transam.h"
#include "access/xact.h"
#include "lib/stringinfo.h"
#include "libpq-fe.h"
#include "miscadmin.h"
#include "utils/timestamp.h"

#include "pgbully.h"

typedef struct PgbConn
{
    int32       node_id;
    PGconn     *conn;

    /*
     * The peer's catalog predates the log_index argument of rpc_heartbeat(),
     * so heartbeats to it use the three-argument form.  Re-learnt with every
     * new connection, so an upgraded peer is picked up after a reconnect.
     */
    bool        legacy_heartbeat;

    /*
     * Likewise for the sender_id argument of the data and membership
     * handlers and the membership arguments of rpc_coordinator(), which came
     * together: the peer's catalog predates them, so calls to it leave them
     * out.
     */
    bool        legacy_sender;
    bool        busy;           /* a staged write's answer is still owed */
} PgbConn;

static PgbConn conn_cache[PGBULLY_MAX_NODES];
static int     conn_cache_n = 0;

/*
 * Drop all cached connections.  Called on configuration reload so that
 * changed conninfo strings take effect.
 */
void
pgbully_transport_reset(void)
{
    int         i;

    for (i = 0; i < conn_cache_n; i++)
    {
        if (conn_cache[i].conn)
            PQfinish(conn_cache[i].conn);
        conn_cache[i].conn = NULL;
    }
    conn_cache_n = 0;
}

static PgbConn *
cache_slot(int32 node_id)
{
    int         i;

    for (i = 0; i < conn_cache_n; i++)
    {
        if (conn_cache[i].node_id == node_id)
            return &conn_cache[i];
    }
    if (conn_cache_n >= PGBULLY_MAX_NODES)
        return NULL;

    conn_cache[conn_cache_n].node_id = node_id;
    conn_cache[conn_cache_n].conn = NULL;
    conn_cache[conn_cache_n].legacy_heartbeat = false;
    conn_cache[conn_cache_n].legacy_sender = false;
    conn_cache[conn_cache_n].busy = false;
    return &conn_cache[conn_cache_n++];
}

/*
 * Return a live connection to the peer, (re)connecting if necessary.
 * Returns NULL on failure.
 */
static PGconn *
get_conn(const PgbPeer *peer)
{
    PgbConn    *slot = cache_slot(peer->node_id);
    char        secs[16];
    int         connect_secs;

    if (slot == NULL)
        return NULL;

    /*
     * pgbully_stage_kv_write() stops waiting once a majority holds the row,
     * leaving the slower peers' answers in flight.  Collect one that has
     * arrived since; a connection still waiting on its answer cannot take a
     * new query, so it is dropped and opened afresh.
     */
    if (slot->conn != NULL && slot->busy)
    {
        if (PQconsumeInput(slot->conn))
        {
            while (!PQisBusy(slot->conn))
            {
                PGresult   *res = PQgetResult(slot->conn);

                if (res == NULL)
                {
                    slot->busy = false;
                    break;
                }
                PQclear(res);
            }
        }
        if (slot->busy)
        {
            PQfinish(slot->conn);
            slot->conn = NULL;
            slot->busy = false;
        }
    }

    if (slot->conn != NULL)
    {
        if (PQstatus(slot->conn) == CONNECTION_OK)
            return slot->conn;
        /* stale -- try to recover the socket before giving up */
        PQreset(slot->conn);
        if (PQstatus(slot->conn) == CONNECTION_OK)
            return slot->conn;
        PQfinish(slot->conn);
        slot->conn = NULL;
    }

    /*
     * libpq's connect_timeout is in whole seconds with an effective floor of
     * 2s, so round our millisecond GUC up to at least 1.  TCP keepalives let
     * us notice a peer that vanishes mid-connection.
     */
    connect_secs = pgbully_connect_timeout_ms / 1000;
    if (connect_secs < 1)
        connect_secs = 1;
    snprintf(secs, sizeof(secs), "%d", connect_secs);

    /*
     * Hand the peer's conninfo to libpq as an expandable dbname rather than
     * appending our settings to it as text.  Appending works for the
     * "key=value" form but corrupts a postgresql:// URI, which libpq then
     * refuses -- leaving the peer silently unreachable.  The settings after
     * dbname override anything the conninfo says about the same keywords.
     */
    {
        const char *keywords[] = {
            "dbname", "connect_timeout", "keepalives", "keepalives_idle",
            "keepalives_interval", "keepalives_count", "application_name",
            NULL
        };
        const char *values[] = {
            peer->conninfo, secs, "1", "2", "2", "2", "pgbully", NULL
        };

        slot->conn = PQconnectdbParams(keywords, values, 1);
        slot->legacy_heartbeat = false;
        slot->legacy_sender = false;
    }

    if (PQstatus(slot->conn) != CONNECTION_OK)
    {
        PQfinish(slot->conn);
        slot->conn = NULL;
        return NULL;
    }

    /* Bound every subsequent call so a hung server cannot block us. */
    {
        char        cmd[64];
        PGresult   *res;

        snprintf(cmd, sizeof(cmd), "SET statement_timeout = %d",
                 pgbully_connect_timeout_ms);
        res = PQexec(slot->conn, cmd);
        if (PQresultStatus(res) != PGRES_COMMAND_OK)
        {
            /* A connection that cannot even bound its own queries is useless. */
            PQclear(res);
            PQfinish(slot->conn);
            slot->conn = NULL;
            return NULL;
        }
        PQclear(res);
    }

    return slot->conn;
}

/*
 * Run a one-row, one-column query against the peer and hand the textual
 * result (or NULL) to the caller.  Returns a PgbRpcResult.
 */
static PgbRpcResult
call_scalar_state(const PgbPeer *peer, const char *sql,
                  int nparams, const char *const *params,
                  char *result_buf, size_t result_buflen,
                  char *sqlstate_out)
{
    PGconn     *conn = get_conn(peer);
    PGresult   *res;
    PgbRpcResult rc = PGB_RPC_OK;

    if (sqlstate_out)
        sqlstate_out[0] = '\0';

    if (conn == NULL)
        return PGB_RPC_UNREACHABLE;

    res = PQexecParams(conn, sql, nparams, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK)
    {
        const char *state = PQresultErrorField(res, PG_DIAG_SQLSTATE);

        if (sqlstate_out && state)
            strlcpy(sqlstate_out, state, 6);
        PQclear(res);
        /* connection may be broken; force a fresh one next time */
        {
            PgbConn *slot = cache_slot(peer->node_id);

            if (slot && slot->conn)
            {
                PQfinish(slot->conn);
                slot->conn = NULL;
            }
        }
        return PGB_RPC_UNREACHABLE;
    }

    if (result_buf && result_buflen > 0)
    {
        result_buf[0] = '\0';
        if (PQntuples(res) >= 1 && !PQgetisnull(res, 0, 0))
            strlcpy(result_buf, PQgetvalue(res, 0, 0), result_buflen);
    }

    PQclear(res);
    return rc;
}

static PgbRpcResult
call_scalar(const PgbPeer *peer, const char *sql,
            int nparams, const char *const *params,
            char *result_buf, size_t result_buflen)
{
    return call_scalar_state(peer, sql, nparams, params,
                             result_buf, result_buflen, NULL);
}

/*
 * Call a data or membership handler, telling it who is calling.
 *
 * The handler refuses a sender that is not a member of its cluster, so it
 * has to know the sender's id.  sql ends with "sender_id => $N", N being
 * nparams + 1; params has room for that one more parameter, which is filled
 * in here.  The argument is passed by name.  A peer whose catalog predates it
 * answers with undefined_function, and is called with legacy_sql instead,
 * which leaves it out -- the same fallback the heartbeat uses, so that a
 * rolling upgrade does not count the peer unreachable.
 */
static PgbRpcResult
call_with_sender(const PgbPeer *peer, const char *sql, const char *legacy_sql,
                 int nparams, const char **params,
                 char *result_buf, size_t result_buflen)
{
    /*
     * Static, not on the stack: its address is stored in the caller's params
     * array, which outlives this call.  A backend is single-threaded.
     */
    static char sender[16];
    char        sqlstate[6];
    PgbConn    *slot = cache_slot(peer->node_id);
    PgbRpcResult rc = PGB_RPC_UNREACHABLE;
    bool        legacy;

    snprintf(sender, sizeof(sender), "%d", PgbCtl->my_node_id);
    params[nparams] = sender;

    legacy = (slot != NULL && slot->legacy_sender);
    if (!legacy)
    {
        rc = call_scalar_state(peer, sql, nparams + 1, params,
                               result_buf, result_buflen, sqlstate);
        legacy = (rc != PGB_RPC_OK && strcmp(sqlstate, "42883") == 0);
    }
    if (legacy)
    {
        rc = call_scalar(peer, legacy_sql, nparams, params,
                         result_buf, result_buflen);
        /* Set only now, on the connection that answered; see the heartbeat. */
        if (rc == PGB_RPC_OK && slot != NULL)
            slot->legacy_sender = true;
    }
    return rc;
}

PgbRpcResult
pgbully_send_ping(const PgbPeer *peer, int32 *peer_id_out)
{
    char        buf[32];
    PgbRpcResult rc;

    rc = call_scalar(peer, "SELECT pgbully.rpc_ping()", 0, NULL,
                     buf, sizeof(buf));
    if (rc == PGB_RPC_OK && peer_id_out)
        *peer_id_out = (int32) strtol(buf, NULL, 10);
    return rc;
}

/*
 * Returns PGB_RPC_DECLINED when the peer answers but is not taking part in
 * elections -- disabled, or not a configured member -- and so will never
 * announce itself.  A lower node must not wait for it.
 */
PgbRpcResult
pgbully_send_election(const PgbPeer *peer)
{
    char        from[16];
    char        buf[16];
    const char *params[1];
    PgbRpcResult rc;

    snprintf(from, sizeof(from), "%d", PgbCtl->my_node_id);
    params[0] = from;

    rc = call_scalar(peer, "SELECT pgbully.rpc_election($1)",
                     1, params, buf, sizeof(buf));
    if (rc == PGB_RPC_OK && buf[0] == '\0')
        return PGB_RPC_DECLINED;
    return rc;
}

/*
 * *peer_term_out gets the term the peer answers with.  One above ours means
 * the peer did not accept us: it holds a newer term, or a newer membership
 * that leaves us out.
 *
 * The membership term and version go by name, with the same fallback for an
 * older catalog as the heartbeat's.
 */
PgbRpcResult
pgbully_send_coordinator(const PgbPeer *peer, int32 leader_id, int64 term,
                         int64 member_term, int64 member_version,
                         int64 *peer_term_out)
{
    char        a[16];
    char        b[24];
    char        c[24];
    char        d[24];
    char        buf[24];
    char        sqlstate[6];
    const char *params[4];
    PgbConn    *slot = cache_slot(peer->node_id);
    PgbRpcResult rc = PGB_RPC_UNREACHABLE;
    bool        legacy;

    snprintf(a, sizeof(a), "%d", leader_id);
    snprintf(b, sizeof(b), INT64_FORMAT, term);
    snprintf(c, sizeof(c), INT64_FORMAT, member_term);
    snprintf(d, sizeof(d), INT64_FORMAT, member_version);
    params[0] = a;
    params[1] = b;
    params[2] = c;
    params[3] = d;

    legacy = (slot != NULL && slot->legacy_sender);
    if (!legacy)
    {
        rc = call_scalar_state(peer,
                               "SELECT pgbully.rpc_coordinator($1, $2,"
                               " member_term => $3, member_version => $4)",
                               4, params, buf, sizeof(buf), sqlstate);
        legacy = (rc != PGB_RPC_OK && strcmp(sqlstate, "42883") == 0);
    }
    if (legacy)
    {
        rc = call_scalar(peer, "SELECT pgbully.rpc_coordinator($1, $2)",
                         2, params, buf, sizeof(buf));
        if (rc == PGB_RPC_OK && slot != NULL)
            slot->legacy_sender = true;
    }
    if (rc == PGB_RPC_OK && peer_term_out)
        *peer_term_out = (int64) strtoll(buf, NULL, 10);
    return rc;
}

PgbRpcResult
pgbully_send_heartbeat(const PgbPeer *peer, int32 leader_id, int64 term,
                       int64 kv_version, int64 log_index,
                       int64 member_term, int64 member_version,
                       int64 *peer_term_out)
{
    char        a[16];
    char        b[24];
    char        c[24];
    char        d[24];
    char        e[24];
    char        f[24];
    char        buf[24];
    char        sqlstate[6];
    const char *params[6];
    PgbConn    *slot = cache_slot(peer->node_id);
    PgbRpcResult rc = PGB_RPC_UNREACHABLE;
    bool        legacy;

    snprintf(a, sizeof(a), "%d", leader_id);
    snprintf(b, sizeof(b), INT64_FORMAT, term);
    snprintf(c, sizeof(c), INT64_FORMAT, kv_version);
    snprintf(d, sizeof(d), INT64_FORMAT, log_index);
    snprintf(e, sizeof(e), INT64_FORMAT, member_term);
    snprintf(f, sizeof(f), INT64_FORMAT, member_version);
    params[0] = a;
    params[1] = b;
    params[2] = c;
    params[3] = d;
    params[4] = e;
    params[5] = f;

    /*
     * The log index and the membership term and version are passed by name,
     * so they do not depend on where they sit in rpc_heartbeat()'s argument
     * list.  A peer whose catalog lacks them answers with
     * undefined_function.  Fall back to the
     * three-argument form for it rather than counting it unreachable, which
     * would start an election in the middle of a rolling upgrade.
     */
    legacy = (slot != NULL && slot->legacy_heartbeat);
    if (!legacy)
    {
        rc = call_scalar_state(peer,
                               "SELECT pgbully.rpc_heartbeat($1, $2, $3,"
                               " log_index => $4, member_term => $5,"
                               " member_version => $6)",
                               6, params, buf, sizeof(buf), sqlstate);
        legacy = (rc != PGB_RPC_OK && strcmp(sqlstate, "42883") == 0);
    }
    if (legacy)
    {
        rc = call_scalar(peer, "SELECT pgbully.rpc_heartbeat($1, $2, $3)",
                         3, params, buf, sizeof(buf));

        /*
         * The failed call above dropped the connection, and reconnecting
         * cleared the flag, so set it only now, on the connection that
         * answered.
         */
        if (rc == PGB_RPC_OK && slot != NULL)
            slot->legacy_heartbeat = true;
    }
    if (rc == PGB_RPC_OK && peer_term_out)
        *peer_term_out = (int64) strtoll(buf, NULL, 10);
    return rc;
}

/* -------------------------------------------------------------------------
 * Key/value replication
 *
 * These two run in an ordinary backend rather than in the worker.  That is
 * safe because the connection cache above is file-static and therefore
 * process-local: a backend that pushes a write simply builds up its own
 * connections, quite separate from the worker's.
 * ------------------------------------------------------------------------- */

/*
 * Push one applied key/value row to a peer.  The peer decides whether to
 * accept it; a stale term or an older version is silently ignored there.
 */
PgbRpcResult
pgbully_send_kv_apply(const PgbPeer *peer, const char *key, const char *value,
                      bool deleted, int64 version, int64 term)
{
    char        v[24];
    char        t[24];
    const char *params[6];

    snprintf(v, sizeof(v), INT64_FORMAT, version);
    snprintf(t, sizeof(t), INT64_FORMAT, term);

    params[0] = key;
    params[1] = value;               /* NULL for a tombstone */
    params[2] = deleted ? "t" : "f";
    params[3] = v;
    params[4] = t;

    return call_with_sender(peer,
                            "SELECT pgbully.rpc_kv_apply($1, $2, $3, $4, $5,"
                            " sender_id => $6)",
                            "SELECT pgbully.rpc_kv_apply($1, $2, $3, $4, $5)",
                            5, params, NULL, 0);
}

/*
 * Fetch every row a peer has applied after from_version.  On success
 * *result_out holds a PGresult of (key, value, deleted, version, term) that
 * the caller must PQclear().
 */
PgbRpcResult
pgbully_fetch_kv_since(const PgbPeer *peer, int64 from_version,
                       void **result_out)
{
    PGconn     *conn;
    PGresult   *res;
    char        v[24];
    const char *params[1];

    *result_out = NULL;

    conn = get_conn(peer);
    if (conn == NULL)
        return PGB_RPC_UNREACHABLE;

    snprintf(v, sizeof(v), INT64_FORMAT, from_version);
    params[0] = v;

    res = PQexecParams(conn,
                       "SELECT key, value, deleted, version, term"
                       " FROM pgbully.rpc_kv_since($1) ORDER BY version",
                       1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK)
    {
        PgbConn    *slot;

        PQclear(res);
        slot = cache_slot(peer->node_id);
        if (slot && slot->conn)
        {
            PQfinish(slot->conn);
            slot->conn = NULL;
        }
        return PGB_RPC_UNREACHABLE;
    }

    *result_out = res;
    return PGB_RPC_OK;
}

/*
 * Ask the leader to reconcile the members' stores into its own; see
 * rpc_kv_reconcile().  The leader contacts the other members meanwhile, so
 * the call may take longer than the statement timeout these connections
 * otherwise run with, which is lifted for it.  *leader_term is set to the
 * term the leader answers with.  PGB_RPC_DECLINED if it does not lead.
 */
PgbRpcResult
pgbully_send_kv_reconcile(const PgbPeer *peer, int64 history_term,
                          int64 version, int64 *leader_term)
{
    PGconn     *conn;
    PGresult   *res;
    char        h[24];
    char        v[24];
    char        buf[24];
    char        cmd[64];
    const char *params[3];
    PgbRpcResult rc;

    *leader_term = 0;

    conn = get_conn(peer);
    if (conn == NULL)
        return PGB_RPC_UNREACHABLE;

    res = PQexec(conn, "SET statement_timeout = 0");
    PQclear(res);

    snprintf(h, sizeof(h), INT64_FORMAT, history_term);
    snprintf(v, sizeof(v), INT64_FORMAT, version);
    params[0] = h;
    params[1] = v;

    rc = call_with_sender(peer,
                          "SELECT pgbully.rpc_kv_reconcile($1, $2, sender_id => $3)",
                          "SELECT pgbully.rpc_kv_reconcile($1, $2)",
                          2, params, buf, sizeof(buf));

    /* A failed call drops the connection; put the timeout back if not. */
    {
        PgbConn    *slot = cache_slot(peer->node_id);

        if (slot != NULL && slot->conn != NULL)
        {
            snprintf(cmd, sizeof(cmd), "SET statement_timeout = %d",
                     pgbully_connect_timeout_ms);
            res = PQexec(slot->conn, cmd);
            PQclear(res);
        }
    }

    if (rc != PGB_RPC_OK)
        return rc;
    if (buf[0] == '\0')
        return PGB_RPC_DECLINED;
    *leader_term = strtoll(buf, NULL, 10);
    return PGB_RPC_OK;
}

/* -------------------------------------------------------------------------
 * Log replication
 *
 * Like the key/value calls above, these run in an ordinary backend.
 * ------------------------------------------------------------------------- */

/*
 * Push one log entry to a peer.  leader_term is the sender's current term,
 * which the peer fences on; entry_term is the term recorded in the entry,
 * which log_append() lets be older; prev_term is the term of the sender's
 * entry just before it, which the peer must hold for the entry to be taken
 * (-1 skips the check).  PGB_RPC_DECLINED if the peer refused it.
 */
PgbRpcResult
pgbully_send_log_apply(const PgbPeer *peer, int64 log_index, int64 entry_term,
                       const char *data, int64 commit_index, int64 leader_term,
                       int64 prev_term)
{
    char        i[24];
    char        t[24];
    char        c[24];
    char        l[24];
    char        p[24];
    char        buf[24];
    const char *params[7];
    PgbRpcResult rc;

    snprintf(i, sizeof(i), INT64_FORMAT, log_index);
    snprintf(t, sizeof(t), INT64_FORMAT, entry_term);
    snprintf(c, sizeof(c), INT64_FORMAT, commit_index);
    snprintf(l, sizeof(l), INT64_FORMAT, leader_term);
    snprintf(p, sizeof(p), INT64_FORMAT, prev_term);

    params[0] = i;
    params[1] = t;
    params[2] = data;
    params[3] = c;
    params[4] = l;
    params[5] = p;

    /* The legacy form has to mention $6 too, or the call fails to plan. */
    rc = call_with_sender(peer,
                          "SELECT pgbully.rpc_log_apply($1, $2, $3, $4, $5,"
                          " prev_term => $6, sender_id => $7)",
                          "SELECT pgbully.rpc_log_apply($1, $2, $3, $4, $5)"
                          " FROM (SELECT $6::bigint) AS prev",
                          6, params, buf, sizeof(buf));
    if (rc == PGB_RPC_OK && buf[0] == '\0')
        return PGB_RPC_DECLINED;
    return rc;
}

/*
 * Run a follower's catch-up on this node in a transaction of its own: call
 * kv_sync(), or log_sync_with_leader() when log is true, over the loopback
 * connection to this node's own pgbully.nodes address, through which the
 * leader already stores its own log entries.
 *
 * A read that is behind catches up this way, so that the rows it pulls are
 * committed whatever becomes of the reader's transaction.  The reader sees
 * them only if its next query takes a new snapshot, and the pull must not
 * wait for a row the reader itself has written, so false is returned at
 * once, and the caller pulls in its own transaction instead, when the
 * transaction uses one snapshot throughout or has written anything.  false
 * too if this node has no address or cannot reach itself.
 */
bool
pgbully_catch_up_on_self(bool log)
{
    PgbPeer     self;
    bool        found = false;
    char        buf[32];
    int         i;

    if (IsolationUsesXactSnapshot() ||
        TransactionIdIsValid(GetTopTransactionIdIfAny()))
        return false;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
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
    LWLockRelease(PgbCtl->lock);

    if (!found)
        return false;

    return call_scalar(&self,
                       log ? "SELECT pgbully.log_sync_with_leader()"
                       : "SELECT pgbully.kv_sync()",
                       0, NULL, buf, sizeof(buf)) == PGB_RPC_OK;
}

/*
 * Fetch every log entry a peer holds after from_index.  On success
 * *result_out holds a PGresult of (log_index, term, data, committed) that
 * the caller must PQclear().
 */
PgbRpcResult
pgbully_fetch_log_since(const PgbPeer *peer, int64 from_index,
                        void **result_out)
{
    PGconn     *conn;
    PGresult   *res;
    char        v[24];
    const char *params[1];

    *result_out = NULL;

    conn = get_conn(peer);
    if (conn == NULL)
        return PGB_RPC_UNREACHABLE;

    snprintf(v, sizeof(v), INT64_FORMAT, from_index);
    params[0] = v;

    res = PQexecParams(conn,
                       "SELECT log_index, term, data, committed"
                       " FROM pgbully.rpc_log_since($1) ORDER BY log_index",
                       1, NULL, params, NULL, NULL, 0);

    if (PQresultStatus(res) != PGRES_TUPLES_OK)
    {
        PgbConn    *slot;

        PQclear(res);
        slot = cache_slot(peer->node_id);
        if (slot && slot->conn)
        {
            PQfinish(slot->conn);
            slot->conn = NULL;
        }
        return PGB_RPC_UNREACHABLE;
    }

    *result_out = res;
    return PGB_RPC_OK;
}

/* -------------------------------------------------------------------------
 * Holding a write on a majority
 *
 * kv_put() and kv_delete() hold the row on the peers -- pending, invisible
 * to reads -- before they return, and count who holds it.  The calls go out
 * to every peer at once, so the wait is bounded by the deadline rather than
 * by the number of peers.  A peer whose call fails is tried again until the
 * deadline: one that is restarting may still come back in time.  A peer that
 * could never be connected to is reported in unreachable[], so that the
 * caller can leave it out of the rest of its transaction instead of waiting
 * out another connection attempt for every write.
 * ------------------------------------------------------------------------- */

#define STAGE_RETRY_MS  100

typedef struct StageCall
{
    PgbConn    *slot;
    bool        inflight;
    bool        done;
    bool        connect_failed; /* a connection attempt failed */
    TimestampTz retry_at;
} StageCall;

static void
stage_drop(StageCall *c)
{
    if (c->slot && c->slot->conn)
        PQfinish(c->slot->conn);
    if (c->slot)
    {
        c->slot->conn = NULL;
        c->slot->busy = false;
    }
    c->inflight = false;
}

int
pgbully_stage_kv_write(const PgbPeer *peers, int npeers,
                       const char *key, const char *value, bool deleted,
                       int64 version, int64 term, TimestampTz deadline,
                       int want, bool *sent, bool *held, bool *unreachable,
                       int64 *higher_term)
{
    StageCall   calls[PGBULLY_MAX_NODES];
    char        v[24];
    char        t[24];
    char        sender[16];
    const char *params[6];
    int         nheld = 0;
    int         i;

    snprintf(v, sizeof(v), INT64_FORMAT, version);
    snprintf(t, sizeof(t), INT64_FORMAT, term);
    snprintf(sender, sizeof(sender), "%d", PgbCtl->my_node_id);
    params[0] = key;
    params[1] = value;
    params[2] = deleted ? "t" : "f";
    params[3] = v;
    params[4] = t;
    params[5] = sender;

    *higher_term = 0;
    memset(calls, 0, sizeof(calls));
    for (i = 0; i < npeers; i++)
    {
        sent[i] = false;
        held[i] = false;
        unreachable[i] = false;
    }

    if (want <= 0)
        return 0;

    PG_TRY();
    {
        for (;;)
        {
            TimestampTz now = GetCurrentTimestamp();
            TimestampTz wake = deadline;
            struct pollfd fds[PGBULLY_MAX_NODES];
            int         map[PGBULLY_MAX_NODES];
            int         nfds = 0;
            int         pending = 0;
            long        wait_ms;

            /* Send to every peer that is due a (re)try. */
            for (i = 0; i < npeers && now < deadline; i++)
            {
                StageCall  *c = &calls[i];
                PGconn     *conn;

                if (c->done || c->inflight || c->retry_at > now)
                    continue;

                conn = get_conn(&peers[i]);
                c->slot = cache_slot(peers[i].node_id);

                /* sender_id by name, as in call_with_sender() */
                if (conn != NULL &&
                    (c->slot->legacy_sender ?
                     PQsendQueryParams(conn,
                                       "SELECT pgbully.rpc_kv_stage($1, $2, $3, $4, $5)",
                                       5, NULL, params, NULL, NULL, 0) :
                     PQsendQueryParams(conn,
                                       "SELECT pgbully.rpc_kv_stage($1, $2, $3, $4, $5,"
                                       " sender_id => $6)",
                                       6, NULL, params, NULL, NULL, 0)))
                {
                    c->inflight = true;
                    c->slot->busy = true;
                    sent[i] = true;
                }
                else
                {
                    if (conn != NULL)
                        stage_drop(c);
                    else
                        c->connect_failed = true;
                    c->retry_at = TimestampTzPlusMilliseconds(GetCurrentTimestamp(),
                                                              STAGE_RETRY_MS);
                }
                now = GetCurrentTimestamp();
            }

            if (nheld >= want || *higher_term > 0 || now >= deadline)
                break;

            for (i = 0; i < npeers; i++)
            {
                StageCall  *c = &calls[i];

                if (c->done)
                    continue;
                pending++;
                if (c->inflight)
                {
                    fds[nfds].fd = PQsocket(c->slot->conn);
                    fds[nfds].events = POLLIN;
                    fds[nfds].revents = 0;
                    map[nfds++] = i;
                }
                else if (c->retry_at < wake)
                    wake = c->retry_at;
            }
            if (pending == 0)
                break;

            wait_ms = (long) ((wake - now) / 1000);
            if (wait_ms > STAGE_RETRY_MS)
                wait_ms = STAGE_RETRY_MS;
            if (wait_ms < 1)
                wait_ms = 1;

            (void) poll(fds, nfds, (int) wait_ms);
            CHECK_FOR_INTERRUPTS();

            for (i = 0; i < nfds; i++)
            {
                StageCall  *c = &calls[map[i]];
                PGconn     *conn = c->slot->conn;
                bool        failed = false;
                bool        answered = false;
                bool        ok = false;
                int64       peer_term = 0;

                if (!PQconsumeInput(conn))
                {
                    stage_drop(c);
                    c->retry_at = TimestampTzPlusMilliseconds(GetCurrentTimestamp(),
                                                              STAGE_RETRY_MS);
                    continue;
                }

                while (!PQisBusy(conn))
                {
                    PGresult   *res = PQgetResult(conn);

                    if (res == NULL)
                    {
                        c->inflight = false;
                        c->slot->busy = false;
                        break;
                    }
                    if (PQresultStatus(res) == PGRES_TUPLES_OK &&
                        PQntuples(res) == 1)
                    {
                        answered = true;
                        if (!PQgetisnull(res, 0, 0))
                        {
                            ok = true;
                            peer_term = strtoll(PQgetvalue(res, 0, 0), NULL, 10);
                        }
                    }
                    else
                    {
                        const char *state = PQresultErrorField(res,
                                                               PG_DIAG_SQLSTATE);

                        /* An older catalog: retry without sender_id. */
                        if (state != NULL && strcmp(state, "42883") == 0)
                            c->slot->legacy_sender = true;
                        failed = true;
                    }
                    PQclear(res);
                }

                if (c->inflight)
                    continue;       /* the rest of the answer is still due */

                if (failed || !answered)
                {
                    if (PQstatus(conn) != CONNECTION_OK)
                        stage_drop(c);
                    c->retry_at = TimestampTzPlusMilliseconds(GetCurrentTimestamp(),
                                                              STAGE_RETRY_MS);
                    continue;
                }

                /* A NULL answer is a refusal that retrying will not change. */
                c->done = true;
                if (!ok)
                    continue;
                if (peer_term > term)
                {
                    if (peer_term > *higher_term)
                        *higher_term = peer_term;
                    continue;
                }
                held[map[i]] = true;
                nheld++;
            }

            /*
             * Stop here rather than at the top of the loop, which would first
             * retry the peers that have not answered -- and a peer that cannot
             * be connected to holds up that pass for a whole connection
             * attempt.
             */
            if (nheld >= want || *higher_term > 0)
                break;
        }
    }
    PG_CATCH();
    {
        /* Do not leave a connection waiting on an answer nobody will read. */
        for (i = 0; i < npeers; i++)
        {
            if (calls[i].inflight)
                stage_drop(&calls[i]);
        }
        PG_RE_THROW();
    }
    PG_END_TRY();

    for (i = 0; i < npeers; i++)
        unreachable[i] = calls[i].connect_failed && !sent[i];

    /* Answers still in flight are collected by get_conn() on next use. */
    return nheld;
}

/*
 * Pushing and discarding rows in batches
 *
 * The leader's commit settles every row the transaction wrote.  One call per
 * row and peer would cost a round trip each, so the rows go to each peer as
 * arrays in a single call that runs rpc_kv_apply() or rpc_kv_discard() over
 * them in order.  The peer handles the whole batch in one transaction: it
 * takes all of it or none, and a batch it did not take is settled when the
 * peer next catches up, like any lost push.
 */

static void append_array_elem(StringInfo buf, const char *s);

/* Append one element to a text array literal; NULL for a null value. */
static void
append_array_value(StringInfo buf, const char *s)
{
    if (buf->len > 1)
        appendStringInfoChar(buf, ',');
    if (s == NULL)
        appendStringInfoString(buf, "NULL");
    else
        append_array_elem(buf, s);
}

static void
append_array_int8(StringInfo buf, int64 v)
{
    if (buf->len > 1)
        appendStringInfoChar(buf, ',');
    appendStringInfo(buf, INT64_FORMAT, v);
}

/*
 * Push n committed rows to a peer in one call.  PGB_RPC_OK means the peer
 * took the batch; anything else that it took none of it.
 */
PgbRpcResult
pgbully_send_kv_apply_batch(const PgbPeer *peer, int n,
                            const char *const *keys,
                            const char *const *values,
                            const bool *deleted,
                            const int64 *versions,
                            const int64 *terms)
{
    StringInfoData k, v, d, ver, t;
    const char *params[6];
    PgbRpcResult rc;
    int         i;

    initStringInfo(&k);
    initStringInfo(&v);
    initStringInfo(&d);
    initStringInfo(&ver);
    initStringInfo(&t);
    appendStringInfoChar(&k, '{');
    appendStringInfoChar(&v, '{');
    appendStringInfoChar(&d, '{');
    appendStringInfoChar(&ver, '{');
    appendStringInfoChar(&t, '{');

    for (i = 0; i < n; i++)
    {
        append_array_value(&k, keys[i]);
        append_array_value(&v, values[i]);
        append_array_value(&d, deleted[i] ? "t" : "f");
        append_array_int8(&ver, versions[i]);
        append_array_int8(&t, terms[i]);
    }

    appendStringInfoChar(&k, '}');
    appendStringInfoChar(&v, '}');
    appendStringInfoChar(&d, '}');
    appendStringInfoChar(&ver, '}');
    appendStringInfoChar(&t, '}');

    params[0] = k.data;
    params[1] = v.data;
    params[2] = d.data;
    params[3] = ver.data;
    params[4] = t.data;

    rc = call_with_sender(peer,
                          "SELECT count(pgbully.rpc_kv_apply(u.k, u.v, u.d, u.ver, u.t,"
                          "                                  sender_id => $6))"
                          " FROM unnest($1::text[], $2::text[], $3::boolean[],"
                          "             $4::bigint[], $5::bigint[]) AS u(k, v, d, ver, t)",
                          "SELECT count(pgbully.rpc_kv_apply(u.k, u.v, u.d, u.ver, u.t))"
                          " FROM unnest($1::text[], $2::text[], $3::boolean[],"
                          "             $4::bigint[], $5::bigint[]) AS u(k, v, d, ver, t)",
                          5, params, NULL, 0);

    pfree(k.data);
    pfree(v.data);
    pfree(d.data);
    pfree(ver.data);
    pfree(t.data);
    return rc;
}

/* Tell a peer, in one call, to drop n rolled-back writes it holds pending. */
PgbRpcResult
pgbully_send_kv_discard_batch(const PgbPeer *peer, int n,
                              const char *const *keys,
                              const int64 *versions)
{
    StringInfoData k, ver;
    const char *params[3];
    PgbRpcResult rc;
    int         i;

    initStringInfo(&k);
    initStringInfo(&ver);
    appendStringInfoChar(&k, '{');
    appendStringInfoChar(&ver, '{');
    for (i = 0; i < n; i++)
    {
        append_array_value(&k, keys[i]);
        append_array_int8(&ver, versions[i]);
    }
    appendStringInfoChar(&k, '}');
    appendStringInfoChar(&ver, '}');

    params[0] = k.data;
    params[1] = ver.data;

    rc = call_with_sender(peer,
                          "SELECT count(pgbully.rpc_kv_discard(u.k, u.ver,"
                          "                                    sender_id => $3))"
                          " FROM unnest($1::text[], $2::bigint[]) AS u(k, ver)",
                          "SELECT count(pgbully.rpc_kv_discard(u.k, u.ver))"
                          " FROM unnest($1::text[], $2::bigint[]) AS u(k, ver)",
                          2, params, NULL, 0);

    pfree(k.data);
    pfree(ver.data);
    return rc;
}

/* -------------------------------------------------------------------------
 * Membership propagation
 *
 * The leader's add_node()/remove_node() pushes from an ordinary backend; a
 * follower's worker pulls, when a heartbeat shows its list is stale, and so
 * does a worker that a peer has refused to follow.
 * ------------------------------------------------------------------------- */

/* Append s to buf as a double-quoted array element. */
static void
append_array_elem(StringInfo buf, const char *s)
{
    appendStringInfoChar(buf, '"');
    for (; *s != '\0'; s++)
    {
        if (*s == '"' || *s == '\\')
            appendStringInfoChar(buf, '\\');
        appendStringInfoChar(buf, *s);
    }
    appendStringInfoChar(buf, '"');
}

PgbRpcResult
pgbully_send_membership(const PgbPeer *peer, int64 sender_term,
                        int64 member_term, int64 member_version,
                        const PgbPeer *list, int n, bool *accepted)
{
    StringInfoData ids;
    StringInfoData conns;
    char        st[24];
    char        mt[24];
    char        mv[24];
    char        buf[8];
    const char *params[6];
    PgbRpcResult rc;
    int         i;

    *accepted = false;

    initStringInfo(&ids);
    initStringInfo(&conns);
    appendStringInfoChar(&ids, '{');
    appendStringInfoChar(&conns, '{');
    for (i = 0; i < n; i++)
    {
        if (i > 0)
        {
            appendStringInfoChar(&ids, ',');
            appendStringInfoChar(&conns, ',');
        }
        appendStringInfo(&ids, "%d", list[i].node_id);
        append_array_elem(&conns, list[i].conninfo);
    }
    appendStringInfoChar(&ids, '}');
    appendStringInfoChar(&conns, '}');

    snprintf(st, sizeof(st), INT64_FORMAT, sender_term);
    snprintf(mt, sizeof(mt), INT64_FORMAT, member_term);
    snprintf(mv, sizeof(mv), INT64_FORMAT, member_version);
    params[0] = st;
    params[1] = mt;
    params[2] = mv;
    params[3] = ids.data;
    params[4] = conns.data;

    rc = call_with_sender(peer,
                          "SELECT pgbully.rpc_membership_apply($1, $2, $3,"
                          " $4::integer[], $5::text[], sender_id => $6)",
                          "SELECT pgbully.rpc_membership_apply($1, $2, $3,"
                          " $4::integer[], $5::text[])",
                          5, params, buf, sizeof(buf));
    if (rc == PGB_RPC_OK)
        *accepted = (buf[0] == 't');

    pfree(ids.data);
    pfree(conns.data);
    return rc;
}

PgbRpcResult
pgbully_fetch_membership(const PgbPeer *peer, int64 *member_term,
                         int64 *member_version, PgbPeer *out, int *n_out)
{
    PGconn     *conn;
    PGresult   *res;
    int         n;
    int         i;

    *n_out = 0;

    conn = get_conn(peer);
    if (conn == NULL)
        return PGB_RPC_UNREACHABLE;

    res = PQexec(conn,
                 "SELECT member_term, member_version, node_id, conninfo"
                 " FROM pgbully.rpc_membership()");
    if (PQresultStatus(res) != PGRES_TUPLES_OK)
    {
        PgbConn    *slot;

        PQclear(res);
        slot = cache_slot(peer->node_id);
        if (slot && slot->conn)
        {
            PQfinish(slot->conn);
            slot->conn = NULL;
        }
        return PGB_RPC_UNREACHABLE;
    }

    n = PQntuples(res);
    if (n == 0 || n > PGBULLY_MAX_NODES)
    {
        PQclear(res);
        return PGB_RPC_DECLINED;
    }

    *member_term = strtoll(PQgetvalue(res, 0, 0), NULL, 10);
    *member_version = strtoll(PQgetvalue(res, 0, 1), NULL, 10);
    for (i = 0; i < n; i++)
    {
        memset(&out[i], 0, sizeof(PgbPeer));
        out[i].node_id = (int32) strtol(PQgetvalue(res, i, 2), NULL, 10);
        strlcpy(out[i].conninfo, PQgetvalue(res, i, 3), PGBULLY_CONNINFO_LEN);
        out[i].in_use = true;
    }
    *n_out = n;

    PQclear(res);
    return PGB_RPC_OK;
}
