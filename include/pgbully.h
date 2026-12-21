/*-------------------------------------------------------------------------
 *
 * pgbully.h
 *      Shared definitions for the pgBully distributed leader-election
 *      extension.
 *
 * pgBully implements the classic "Bully" leader-election algorithm
 * (Garcia-Molina, 1982) for a cluster of PostgreSQL nodes.  Every node runs
 * a background worker that exchanges messages with its peers over libpq.
 * The node with the highest id that is currently reachable always wins the
 * election -- it "bullies" the lower-numbered nodes into submission.
 *
 * Message types (all delivered as SQL function calls on the receiver):
 *
 *   ELECTION(from)         a lower node announces it is starting an election.
 *                          The receiver answers simply by being reachable
 *                          (the libpq call succeeds), and itself starts an
 *                          election because a higher node should take over.
 *
 *   COORDINATOR(id, term)  the new leader announces itself to everyone.
 *
 *   HEARTBEAT(id, term)    the current leader periodically proves liveness.
 *
 *   PING()                 a pure reachability probe.
 *
 * A monotonically increasing "term" is layered on top of the textbook
 * algorithm so that stale COORDINATOR/HEARTBEAT messages from a deposed
 * leader are ignored, and so a leader that discovers a higher term steps
 * down cleanly.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PGBULLY_H
#define PGBULLY_H

#include "postgres.h"

#include "datatype/timestamp.h"
#include "storage/latch.h"
#include "storage/lwlock.h"

/* Extension version, reported by pgbully_get_version(). */
#define PGBULLY_VERSION         "2.0"

#define PGBULLY_MAX_NODES       64
#define PGBULLY_CONNINFO_LEN    512
#define PGBULLY_SHMEM_MAGIC     0x42554C4C  /* "BULL" */

/* Node id used to mean "no leader is currently known". */
#define PGBULLY_NO_LEADER       0

/*
 * Role of this node in the cluster.
 */
typedef enum PgbState
{
    PGB_FOLLOWER = 0,   /* following a known leader (or waiting for one) */
    PGB_CANDIDATE,      /* actively running an election right now */
    PGB_WAITING,        /* sent ELECTION to higher nodes, awaiting a winner */
    PGB_LEADER          /* this node is the elected coordinator */
} PgbState;

/*
 * A configured peer.  The conninfo and node_id come from the
 * pgbully.nodes GUC; the runtime fields are maintained by the worker.
 */
typedef struct PgbPeer
{
    int32           node_id;
    char            conninfo[PGBULLY_CONNINFO_LEN];
    bool            in_use;

    /* runtime state, protected by PgbShared->lock */
    bool            reachable;          /* last contact attempt succeeded */
    TimestampTz     last_seen;          /* last successful contact */
} PgbPeer;

/*
 * Recent commands -- key/value writes and membership changes -- kept so SQL
 * can see what became of each one (pgbully.get_command_status()).  A ring:
 * command id N lives in slot (N - 1) % PGBULLY_MAX_COMMANDS until command
 * N + PGBULLY_MAX_COMMANDS overwrites it.
 */
#define PGBULLY_MAX_COMMANDS    128
#define PGBULLY_CMD_KEY_LEN     128
#define PGBULLY_CMD_CLIENT_LEN  32
#define PGBULLY_CMD_ERROR_LEN   256

typedef enum PgbCmdType
{
    PGB_CMD_ADD_NODE = 0,
    PGB_CMD_REMOVE_NODE,
    PGB_CMD_KV_PUT,
    PGB_CMD_KV_DELETE,
    PGB_CMD_KV_COMPACT,
    PGB_CMD_KV_RESET,
    PGB_CMD_LOG_APPEND,
    PGB_CMD_LOG_COMMIT,
    PGB_CMD_LOG_APPLY
} PgbCmdType;

typedef enum PgbCmdStatus
{
    PGB_CMD_PENDING = 0,    /* accepted, still being carried out */
    PGB_CMD_PROPOSED,       /* sent to the peers, outcome not confirmed */
    PGB_CMD_APPLIED,        /* carried out */
    PGB_CMD_FAILED          /* rejected or raised an error */
} PgbCmdStatus;

typedef struct PgbCommand
{
    int64           id;                 /* 0 = slot never used */
    PgbCmdType      type;
    PgbCmdStatus    status;
    int32           node_id;            /* membership changes only */
    char            key[PGBULLY_CMD_KEY_LEN];          /* key/value only */
    char            client_id[PGBULLY_CMD_CLIENT_LEN];
    char            error[PGBULLY_CMD_ERROR_LEN];

    /*
     * Key/value writes only: the version the write took, how many nodes
     * (the leader included) hold it, and how many make a majority.  0 when
     * not known or not applicable.
     */
    int64           version;
    int32           acked;
    int32           needed;
} PgbCommand;

/*
 * The single shared-memory control block.  All mutable fields are protected
 * by ->lock except where noted.
 */
typedef struct PgbShared
{
    uint32          magic;              /* sanity / re-init detection */
    LWLock         *lock;               /* protects everything below */

    int32           my_node_id;         /* this node's id (from GUC) */
    PgbState        state;
    int64           term;               /* current term/epoch */
    int32           leader_id;          /* current leader, 0 if none */

    TimestampTz     last_heartbeat;     /* last heartbeat heard from leader */
    TimestampTz     election_started;   /* when the current election began */
    TimestampTz     leader_since;       /* when we became leader (if leader) */

    Latch          *worker_latch;       /* worker's latch, for wakeups */
    pid_t           worker_pid;

    /*
     * Inbox flags raised by RPC backends and consumed by the worker.  The
     * worker is woken via worker_latch whenever one is set.
     */
    bool            election_requested; /* a lower node asked us to run one */

    /*
     * A heartbeat found this node's membership differs from the leader's.
     * The heartbeat handler only records it; the worker pulls the leader's
     * list, or hands the leader ours, outside the leader's call.
     */
    bool            member_sync_requested;
    int32           member_sync_leader;
    int64           member_sync_term;
    int64           member_sync_version;

    /*
     * A background worker is handing the leader the key/value rows it lacks
     * (kv.c), started at kv_offer_started.  One at a time.
     */
    bool            kv_offer_running;
    TimestampTz     kv_offer_started;

    /* Verbose worker logging, toggled by pgbully.set_debug(). */
    bool            debug;

    /*
     * Key/value store bookkeeping.  The rows themselves live in the
     * pgbully.kv table; these are the numbers the worker needs to see without
     * a database connection of its own.
     *
     * kv_version is the highest version this node has applied.  Backends
     * maintain it: the leader's kv_put()/kv_delete() bump it, a follower's
     * rpc_kv_apply() raises it.  The leader advertises it on every heartbeat
     * so a follower can tell it has fallen behind and pull what it missed.
     *
     * kv_synced is the contiguous low-water mark: every version up to it is
     * here.  kv_version alone cannot say that, since a push that arrives
     * after one that failed raises it past the hole.  A follower is behind
     * when the leader advertises more than kv_synced, and catches up from
     * there.
     */
    int64           kv_version;         /* highest version applied here */
    int64           kv_synced;          /* every version up to this is here */
    int64           kv_reset_version;   /* version of the last kv_reset() seen */

    /*
     * Reconciling the store after a change of leader (kv.c).  Each node's
     * store follows the history of the leaders whose writes it holds, and
     * after a partition two sides can hold different rows at the same
     * versions.  kv_leader_synced_term is the term in which this node, as
     * leader, last merged its peers' stores into its own;
     * kv_reconciled_version is the version it took when that changed its
     * store, which tells the followers to check theirs again.
     * kv_verified_term is the term in which this node, as follower, last
     * made its store match the leader's.
     */
    int64           kv_leader_synced_term;
    int64           kv_reconciled_version;
    int64           kv_verified_term;

    /*
     * Replicated log bookkeeping, kept the same way: the entries live in
     * pgbully.log, these are the numbers the worker advertises.
     *
     * log_synced is the contiguous mark, as kv_synced is for the store.
     * Bully elects the highest id, not the most complete log, so a leader
     * pulls from each peer, once per term and before it pushes that peer
     * anything, the entries that should replace or extend its own.
     * log_synced_peers lists the peers it has done that with in
     * log_synced_term.  log_verified_term is the term in which this node,
     * as follower, last checked its log against the leader's.
     */
    int64           log_index;          /* highest entry index held here */
    int64           log_synced;         /* every entry up to this is here */
    int64           log_commit_index;   /* highest entry known committed */
    int64           leader_log_index;   /* last index the leader advertised */
    bool            log_seeded;         /* re-read from the table */
    int64           log_synced_term;
    int32           log_nsynced_peers;
    int32           log_synced_peers[PGBULLY_MAX_NODES];
    int64           log_verified_term;
    int64           log_replicated;     /* entries a majority acknowledged */
    int64           log_errors;         /* refused appends, commits, applies */
    int64           leader_kv_version;  /* last version the leader advertised */
    bool            kv_seeded;          /* kv_version re-read from the table */

    /*
     * The leader and term that leader_kv_version and leader_log_index were
     * advertised by.  They are recorded only from the current leader at the
     * current term, and mean nothing once either changes: a deposed leader
     * may have advertised versions the new one never wrote.  See
     * pgbully_advertised_current().
     */
    int32           leader_adv_id;
    int64           leader_adv_term;

    int32           npeers;
    PgbPeer         peers[PGBULLY_MAX_NODES];

    /*
     * Which version of the membership above this node holds (membership.c).
     * The leader numbers each list it makes with its term and the next
     * version; a list is newer when its term is higher, or its term is the
     * same and its version is higher.  (0, 0) means the list was seeded from
     * configuration and has never been changed at runtime.
     *
     * members_changed tells the worker to drop its cached connections, since
     * a member may have been re-pointed at a new address.
     */
    int64           member_term;
    int64           member_version;
    bool            members_changed;

    /*
     * pgbully.initial_cluster_state = 'existing' on a node with no saved
     * membership: it is joining a running cluster.  It takes no part in
     * elections until the leader's add_node() hands it a list naming it.
     */
    bool            joining;

    /* counters (monitoring only) */
    int64           elections_started;
    int64           elections_won;
    int64           heartbeats_sent;
    int64           heartbeats_recv;
    int64           coordinators_recv;
    int64           kv_puts;
    int64           kv_deletes;
    int64           kv_gets;

    /*
     * Replicated rows that arrived from the leader, and how many of them
     * were refused for carrying a stale term.  pgBully applies a row in the
     * call that delivers it, so nothing ever waits in a queue.
     */
    int64           repl_received;
    int64           repl_rejected;

    /* recent commands, see PgbCommand */
    int64           last_command_id;
    PgbCommand      commands[PGBULLY_MAX_COMMANDS];
} PgbShared;

/* ---- GUC-backed configuration (defined in config.c) ---- */
extern int      pgbully_node_id;
extern char    *pgbully_nodes_raw;
extern int      pgbully_heartbeat_interval_ms;
extern int      pgbully_election_timeout_ms;
extern int      pgbully_connect_timeout_ms;
extern bool     pgbully_enabled;
extern int      pgbully_kv_write_timeout_ms;

/* Named-member configuration (see config.c). */
typedef enum PgbClusterState
{
    PGB_CLUSTER_NEW = 0,
    PGB_CLUSTER_EXISTING
} PgbClusterState;

typedef enum PgbLogLevel
{
    PGB_LOG_DEBUG = 0,
    PGB_LOG_INFO,
    PGB_LOG_WARNING,
    PGB_LOG_ERROR
} PgbLogLevel;

extern char    *pgbully_name;
extern char    *pgbully_initial_cluster;
extern int      pgbully_initial_cluster_state;
extern char    *pgbully_data_dir;
extern int      pgbully_log_level;

/*
 * Report a routine message (elevel LOG) or a warning only if
 * pgbully.log_level lets it through.  rest is the parenthesized errmsg()...
 * list ereport() takes.
 */
#define pgb_log(elevel, rest) \
    do { \
        if (((elevel) >= WARNING && pgbully_log_level <= PGB_LOG_WARNING) || \
            ((elevel) < WARNING && pgbully_log_level <= PGB_LOG_INFO)) \
            ereport((elevel), rest); \
    } while (0)

/* ---- global shared state pointer (defined in shmem.c) ---- */
extern PgbShared *PgbCtl;

/* ---- shmem.c ---- */
extern Size pgbully_shmem_size(void);
extern void pgbully_shmem_request(void);
extern void pgbully_shmem_startup(void);
extern bool pgbully_attach_shmem(void);     /* attach from a normal backend */
extern void pgbully_set_term(int64 term);   /* caller holds PgbCtl->lock */
extern void pgbully_data_path(char *buf, const char *file); /* MAXPGPATH */

/*
 * Key/value versions issued to transactions that are still open, one slot
 * per backend.  The leader advertises only versions below the lowest of
 * them; see pgbully_kv_advertised().  Callers hold PgbCtl->lock.
 */
extern void pgbully_inflight_note(int64 version);
extern void pgbully_inflight_clear(void);
extern int64 pgbully_kv_advertised(void);

/*
 * True if leader_kv_version and leader_log_index were advertised by the
 * node that leads now, in the current term.  Until that leader's first
 * heartbeat they say nothing about what it holds.  Caller holds
 * PgbCtl->lock.
 */
static inline bool
pgbully_advertised_current(void)
{
    return PgbCtl->leader_id != PGBULLY_NO_LEADER &&
        PgbCtl->leader_adv_id == PgbCtl->leader_id &&
        PgbCtl->leader_adv_term == PgbCtl->term;
}

/* ---- config.c ---- */
extern void pgbully_define_gucs(void);
extern int  pgbully_parse_nodes(const char *raw, PgbPeer *out, int max,
                                char **errmsg);
extern void pgbully_load_peers(void);       /* (re)load peers into shmem */
extern int  pgbully_parse_initial_cluster(const char *raw, PgbPeer *out,
                                          char (*names)[NAMEDATALEN],
                                          int max, char **errmsg);
extern int32 pgbully_resolve_node_id(void);

/* ---- transport.c ---- */
typedef enum PgbRpcResult
{
    PGB_RPC_OK = 0,
    PGB_RPC_UNREACHABLE,        /* could not connect / call failed */
    PGB_RPC_DECLINED,           /* reachable, but not taking part */
    PGB_RPC_BADCONFIG
} PgbRpcResult;

extern PgbRpcResult pgbully_send_election(const PgbPeer *peer);
extern PgbRpcResult pgbully_send_coordinator(const PgbPeer *peer,
                                             int32 leader_id, int64 term,
                                             int64 member_term,
                                             int64 member_version,
                                             int64 *peer_term_out);
extern PgbRpcResult pgbully_send_heartbeat(const PgbPeer *peer,
                                           int32 leader_id, int64 term,
                                           int64 kv_version, int64 log_index,
                                           int64 member_term,
                                           int64 member_version,
                                           int64 *peer_term_out);

/*
 * Key/value replication.  Unlike the calls above, these run in an ordinary
 * backend rather than the worker: the leader's kv_put() pushes each write
 * out, and a follower that has fallen behind pulls the rows it missed.  The
 * connection cache is process-local, so a backend simply keeps its own.
 *
 * pgbully_fetch_kv_since() hands back a PGresult the caller must PQclear();
 * it is declared void * so that libpq-fe.h stays out of this header.
 */
extern PgbRpcResult pgbully_send_kv_apply(const PgbPeer *peer,
                                          const char *key, const char *value,
                                          bool deleted, int64 version,
                                          int64 term);
extern PgbRpcResult pgbully_fetch_kv_since(const PgbPeer *peer,
                                           int64 from_version,
                                           void **result_out);
extern PgbRpcResult pgbully_send_kv_reconcile(const PgbPeer *peer,
                                              int64 history_term,
                                              int64 version,
                                              int64 *leader_term);

/*
 * Log replication, also run from ordinary backends.  pgbully_send_log_apply()
 * returns PGB_RPC_DECLINED if the peer refused the entry: as coming from an
 * older term, or because the peer does not hold the entry before it at
 * prev_term (-1 skips that check), or would have to give up a committed
 * entry for it.  pgbully_fetch_log_since() hands back a PGresult of
 * (log_index, term, data, committed) the caller must PQclear().
 */
extern PgbRpcResult pgbully_send_log_apply(const PgbPeer *peer,
                                           int64 log_index, int64 entry_term,
                                           const char *data,
                                           int64 commit_index,
                                           int64 leader_term,
                                           int64 prev_term);
extern PgbRpcResult pgbully_fetch_log_since(const PgbPeer *peer,
                                            int64 from_index,
                                            void **result_out);

/*
 * Run a follower's catch-up of the store, or of the log, on this node in a
 * transaction of its own, over a loopback connection.  false when the
 * caller's transaction cannot use it, or this node cannot reach itself.
 */
extern bool pgbully_catch_up_on_self(bool log);

/*
 * Hold a key/value write on the peers, pending, without making it visible,
 * and wait until want of them hold it, one of them reports a newer term, or
 * the deadline passes.  sent[i] is set for every peer the row was sent to,
 * held[i] for every peer that confirmed holding it, unreachable[i] for every
 * peer that could not be connected to at all, and *higher_term to the
 * highest term above ours that a peer reported (0 if none).  Returns the
 * number of peers that hold it.
 *
 * At commit the leader settles the transaction's writes on each peer in
 * batches: pgbully_send_kv_apply_batch() pushes committed rows and
 * pgbully_send_kv_discard_batch() drops rolled-back ones.  A peer takes a
 * batch whole or not at all.
 */
extern int  pgbully_stage_kv_write(const PgbPeer *peers, int npeers,
                                   const char *key, const char *value,
                                   bool deleted, int64 version, int64 term,
                                   TimestampTz deadline, int want,
                                   bool *sent, bool *held,
                                   bool *unreachable, int64 *higher_term);
extern PgbRpcResult pgbully_send_kv_apply_batch(const PgbPeer *peer, int n,
                                                const char *const *keys,
                                                const char *const *values,
                                                const bool *deleted,
                                                const int64 *versions,
                                                const int64 *terms);
extern PgbRpcResult pgbully_send_kv_discard_batch(const PgbPeer *peer, int n,
                                                  const char *const *keys,
                                                  const int64 *versions);

/*
 * Membership propagation (membership.c).  The leader's add_node() and
 * remove_node() push the new list from an ordinary backend; the worker of a
 * follower whose list is stale pulls the leader's.
 *
 * pgbully_send_membership() sets *accepted when the peer now holds exactly
 * the list it was sent.  pgbully_fetch_membership() fills out[] (room for
 * PGBULLY_MAX_NODES entries) and returns PGB_RPC_DECLINED if the peer sent
 * no list at all.
 */
extern PgbRpcResult pgbully_send_membership(const PgbPeer *peer,
                                            int64 sender_term,
                                            int64 member_term,
                                            int64 member_version,
                                            const PgbPeer *list, int n,
                                            bool *accepted);
extern PgbRpcResult pgbully_fetch_membership(const PgbPeer *peer,
                                             int64 *member_term,
                                             int64 *member_version,
                                             PgbPeer *out, int *n);

/* ---- membership.c ---- */
extern bool pgbully_membership_newer(int64 term_a, int64 version_a,
                                     int64 term_b, int64 version_b);
extern bool pgbully_membership_load(PgbPeer *out, int *n,
                                    int64 *member_term,
                                    int64 *member_version);
extern bool pgbully_membership_install(int64 member_term,
                                       int64 member_version,
                                       const PgbPeer *list, int n);
extern bool pgbully_is_member(int32 node_id);   /* caller holds lock */
extern bool pgbully_sender_refused(int32 sender_id, const char *what);
extern bool pgbully_membership_pull(const PgbPeer *peer);
extern int  pgbully_membership_propagate(int64 member_term,
                                         int64 member_version,
                                         const PgbPeer *old_list, int old_n,
                                         const PgbPeer *new_list, int new_n);
extern void pgbully_membership_leader_sync(void);
extern void pgbully_membership_on_heartbeat(int32 leader_id,
                                            int64 member_term,
                                            int64 member_version);

/* ---- kv.c ---- */

/*
 * Called from the heartbeat handler when the leader advertises a version
 * lower than ours: it took the election on its id, not on how current its
 * store is, so we hand it what it is missing.  pgbully_kv_offer_start()
 * returns at once and leaves the offer to a background worker, which runs
 * pgbully_kv_offer_main(); the leader's heartbeat does not wait for it.
 */
extern void pgbully_kv_offer_start(int32 leader_id, int64 leader_version);
PGDLLEXPORT void pgbully_kv_offer_main(Datum main_arg);
extern PgbRpcResult pgbully_send_ping(const PgbPeer *peer, int32 *peer_id_out);
extern void pgbully_transport_reset(void);  /* drop all cached connections */

/* ---- commands.c ---- */
extern int64 pgbully_command_begin(PgbCmdType type, int32 node_id,
                                   const char *key);
extern void pgbully_command_finish(int64 id, PgbCmdStatus status,
                                   const char *error);
extern void pgbully_command_fail_from_error(int64 id, MemoryContext cxt);
extern void pgbully_command_report(int64 id, PgbCmdStatus status,
                                   const char *message, int64 version,
                                   int32 acked, int32 needed);

/* ---- worker.c ---- */
extern void pgbully_register_worker(void);
PGDLLEXPORT void pgbully_worker_main(Datum main_arg);

/* ---- helpers shared between modules ---- */
extern const char *pgbully_state_name(PgbState s);

/*
 * cluster_api.c implements the standard cluster-management interface
 * (pgbully.init(), pgbully.get_cluster_status(), ...) on top of the state
 * above, and kv.c the leader-owned key/value store (pgbully.kv_put() and
 * friends).  Everything either exposes is SQL-callable, so neither needs an
 * entry here.
 */

#endif                          /* PGBULLY_H */
