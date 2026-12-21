/*-------------------------------------------------------------------------
 *
 * membership.c
 *      Leader-owned, versioned and persisted cluster membership.
 *
 * pgbully.nodes describes the cluster a node starts with.  After that the
 * membership belongs to the leader: pgbully.add_node() and
 * pgbully.remove_node() run only there, and every list the leader makes is
 * numbered with its term and the next version.  A list is newer than
 * another when its term is higher, or its term is the same and its version
 * is higher, so a list made under a newer leader wins over anything a
 * deposed one made.
 *
 * How a list travels
 * ------------------
 *   push       the leader installs the new list locally, then sends it to
 *              every member of the old and the new list over
 *              rpc_membership_apply().  The change is confirmed once a
 *              majority of the new list -- the leader included -- holds it.
 *              Members that are dropped receive it too, so they learn they
 *              are out and their worker goes idle.
 *
 *   catch-up   the leader advertises the term and version of its list on
 *              every heartbeat.  A follower holding an older list pulls the
 *              leader's over rpc_membership(); one holding a newer list --
 *              the leader was down when it changed -- offers its own back,
 *              exactly as the key/value store does.
 *
 *   restart    every installed list is written to pgbully.members in the
 *              data directory (or pgbully.data_dir) with a durable rename,
 *              and read back when the worker starts.  From then on
 *              pgbully.nodes is ignored: it only seeds the list a node
 *              starts with.
 *
 * Stale members
 * -------------
 * A node removed while it was down still holds the old list when it comes
 * back, and the Bully algorithm would let it announce itself to the rest.
 * So a member ignores COORDINATOR from a node that is not in its list, and
 * HEARTBEAT from one that is not in its list unless that node advertises a
 * newer membership (a member just added, which the others have not heard
 * about yet).
 *
 * The file format is line-oriented text:
 *
 *      # pgBully membership ...
 *      term <term>
 *      version <version>
 *      node <id> <conninfo>
 *      ...
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <unistd.h>

#include "catalog/pg_type.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "storage/fd.h"
#include "storage/latch.h"
#include "storage/lwlock.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/timestamp.h"

#include "compat.h"
#include "pgbully.h"

PG_FUNCTION_INFO_V1(pgbully_rpc_membership_apply);
PG_FUNCTION_INFO_V1(pgbully_rpc_membership);

#define PGBULLY_MEMBERS_FILE    "pgbully.members"
#define PGBULLY_MEMBERS_TMP     "pgbully.members.tmp"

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

/* Is list (term_a, version_a) newer than (term_b, version_b)? */
bool
pgbully_membership_newer(int64 term_a, int64 version_a,
                         int64 term_b, int64 version_b)
{
    if (term_a != term_b)
        return term_a > term_b;
    return version_a > version_b;
}

/* Is node_id in this node's membership?  Caller holds PgbCtl->lock. */
bool
pgbully_is_member(int32 node_id)
{
    int         i;

    for (i = 0; i < PgbCtl->npeers; i++)
    {
        if (PgbCtl->peers[i].in_use && PgbCtl->peers[i].node_id == node_id)
            return true;
    }
    return false;
}

/*
 * Should a data or membership call from sender_id be refused?
 *
 * A node removed while it was down comes back holding the old membership,
 * which still names it, and may elect itself.  Its calls carry a term at
 * least as new as ours, so the term alone does not stop them; the sender has
 * to be a member.  0 means the sender's catalog is too old to say who it
 * is, and the call is let through as before.  what names the call, for the
 * log.
 */
bool
pgbully_sender_refused(int32 sender_id, const char *what)
{
    bool        refused;

    if (sender_id <= 0)
        return false;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    refused = (sender_id != PgbCtl->my_node_id &&
               !pgbully_is_member(sender_id));
    LWLockRelease(PgbCtl->lock);

    if (refused)
        pgb_log(LOG,
                (errmsg("pgbully: refusing %s from node %d, which is not a "
                        "member", what, sender_id)));
    return refused;
}

/* Copy the in-use members out of shared memory.  Caller holds the lock. */
static int
copy_members(PgbPeer *out)
{
    int         i;
    int         n = 0;

    for (i = 0; i < PgbCtl->npeers; i++)
    {
        if (PgbCtl->peers[i].in_use)
            out[n++] = PgbCtl->peers[i];
    }
    return n;
}

/* -------------------------------------------------------------------------
 * The membership file
 * ------------------------------------------------------------------------- */

/*
 * Read pgbully.members.  Returns false, leaving the outputs alone, if there
 * is no file or it cannot be used; the caller then seeds from configuration.
 */
bool
pgbully_membership_load(PgbPeer *out, int *n_out, int64 *term_out,
                        int64 *version_out)
{
    FILE       *f;
    char        line[PGBULLY_CONNINFO_LEN + 64];
    long long   term = -1;
    long long   version = -1;
    int         n = 0;
    bool        ok = true;
    char        path[MAXPGPATH];

    pgbully_data_path(path, PGBULLY_MEMBERS_FILE);
    f = AllocateFile(path, "r");
    if (f == NULL)
        return false;

    while (ok && fgets(line, sizeof(line), f) != NULL)
    {
        size_t      len = strlen(line);
        long        id;
        int         pos = 0;

        if (len > 0 && line[len - 1] == '\n')
            line[--len] = '\0';
        else if (!feof(f))
        {
            ok = false;         /* line too long */
            break;
        }

        if (line[0] == '#' || line[0] == '\0')
            continue;
        if (sscanf(line, "term %lld", &term) == 1)
            continue;
        if (sscanf(line, "version %lld", &version) == 1)
            continue;
        if (sscanf(line, "node %ld %n", &id, &pos) == 1 && pos > 0 &&
            id > 0 && id <= PG_INT32_MAX && line[pos] != '\0' &&
            strlen(line + pos) < PGBULLY_CONNINFO_LEN && n < PGBULLY_MAX_NODES)
        {
            memset(&out[n], 0, sizeof(PgbPeer));
            out[n].node_id = (int32) id;
            strlcpy(out[n].conninfo, line + pos, PGBULLY_CONNINFO_LEN);
            out[n].in_use = true;
            n++;
            continue;
        }
        ok = false;
    }
    FreeFile(f);

    if (!ok || term < 0 || version < 0 || n == 0)
    {
        pgb_log(WARNING,
                (errmsg("pgbully: ignoring malformed file \"%s\"", path),
                 errhint("Remove it to start again from pgbully.nodes.")));
        return false;
    }

    *n_out = n;
    *term_out = (int64) term;
    *version_out = (int64) version;
    return true;
}

/*
 * Write the membership in shared memory to pgbully.members.  Caller holds
 * PgbCtl->lock exclusively, so two writers cannot leave an older list in the
 * file than the one in shared memory.  Never raises.
 */
static bool
save_members(void)
{
    FILE       *f;
    bool        ok;
    int         i;
    char        tmp[MAXPGPATH];
    char        path[MAXPGPATH];

    pgbully_data_path(tmp, PGBULLY_MEMBERS_TMP);
    pgbully_data_path(path, PGBULLY_MEMBERS_FILE);
    f = fopen(tmp, "w");
    if (f == NULL)
    {
        ereport(LOG,
                (errcode_for_file_access(),
                 errmsg("pgbully: could not write file \"%s\": %m", tmp)));
        return false;
    }

    ok = fprintf(f, "# pgBully membership.  Written by pgbully; do not edit.\n"
                 "term " INT64_FORMAT "\nversion " INT64_FORMAT "\n",
                 PgbCtl->member_term, PgbCtl->member_version) > 0;
    for (i = 0; ok && i < PgbCtl->npeers; i++)
    {
        if (!PgbCtl->peers[i].in_use)
            continue;
        ok = fprintf(f, "node %d %s\n", PgbCtl->peers[i].node_id,
                     PgbCtl->peers[i].conninfo) > 0;
    }
    ok = ok && fflush(f) == 0 && pg_fsync(fileno(f)) == 0;
    if (fclose(f) != 0)
        ok = false;
    if (!ok)
    {
        ereport(LOG,
                (errcode_for_file_access(),
                 errmsg("pgbully: could not write file \"%s\": %m", tmp)));
        unlink(tmp);
        return false;
    }
    return durable_rename(tmp, path, LOG) == 0;
}

/*
 * Make list the membership, numbered (term, version), and save it.  Caller
 * holds PgbCtl->lock exclusively and has checked that the list is newer
 * than the one held (or is the leader making it).
 *
 * The runtime state of members that stay is kept.  If the leader we follow
 * is no longer a member, forget it and ask for an election.  Returns false
 * if the list could not be saved; it is in shared memory all the same.
 */
bool
pgbully_membership_install(int64 term, int64 version,
                           const PgbPeer *list, int n)
{
    PgbPeer     merged[PGBULLY_MAX_NODES];
    int         i;
    int         j;

    for (i = 0; i < n; i++)
    {
        merged[i] = list[i];
        merged[i].in_use = true;
        merged[i].reachable = false;
        merged[i].last_seen = 0;
        for (j = 0; j < PgbCtl->npeers; j++)
        {
            if (PgbCtl->peers[j].in_use &&
                PgbCtl->peers[j].node_id == list[i].node_id &&
                strcmp(PgbCtl->peers[j].conninfo, list[i].conninfo) == 0)
            {
                merged[i].reachable = PgbCtl->peers[j].reachable;
                merged[i].last_seen = PgbCtl->peers[j].last_seen;
                break;
            }
        }
    }

    memset(PgbCtl->peers, 0, sizeof(PgbCtl->peers));
    memcpy(PgbCtl->peers, merged, sizeof(PgbPeer) * n);
    PgbCtl->npeers = n;
    PgbCtl->member_term = term;
    PgbCtl->member_version = version;
    PgbCtl->members_changed = true;

    /* A joining node is in once the leader's list names it. */
    if (PgbCtl->joining && pgbully_is_member(PgbCtl->my_node_id))
    {
        PgbCtl->joining = false;
        PgbCtl->last_heartbeat = GetCurrentTimestamp();
    }

    if (PgbCtl->leader_id != PGBULLY_NO_LEADER &&
        PgbCtl->leader_id != PgbCtl->my_node_id &&
        !pgbully_is_member(PgbCtl->leader_id))
    {
        PgbCtl->leader_id = PGBULLY_NO_LEADER;
        PgbCtl->election_requested = true;
    }

    return save_members();
}

/* -------------------------------------------------------------------------
 * Propagation, on the leader
 * ------------------------------------------------------------------------- */

/*
 * Send the list (term, version) to every member of old_list and new_list
 * other than this node, and return how many members of new_list hold it,
 * this node included.  Runs in the backend that made the change.
 */
int
pgbully_membership_propagate(int64 term, int64 version,
                             const PgbPeer *old_list, int old_n,
                             const PgbPeer *new_list, int new_n)
{
    int32       my_id;
    int64       cur_term;
    int         acks = 0;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    my_id = PgbCtl->my_node_id;
    cur_term = PgbCtl->term;
    LWLockRelease(PgbCtl->lock);

    for (i = 0; i < new_n; i++)
    {
        bool        accepted = false;

        if (new_list[i].node_id == my_id)
        {
            acks++;
            continue;
        }
        CHECK_FOR_INTERRUPTS();
        if (pgbully_send_membership(&new_list[i], cur_term, term, version,
                                    new_list, new_n, &accepted) == PGB_RPC_OK &&
            accepted)
            acks++;
    }

    /* Tell the members being dropped, so they stop taking part. */
    for (i = 0; i < old_n; i++)
    {
        bool        accepted;
        bool        kept = false;
        int         j;

        if (old_list[i].node_id == my_id)
            continue;
        for (j = 0; j < new_n; j++)
        {
            if (new_list[j].node_id == old_list[i].node_id)
            {
                kept = true;
                break;
            }
        }
        if (kept)
            continue;
        CHECK_FOR_INTERRUPTS();
        (void) pgbully_send_membership(&old_list[i], cur_term, term, version,
                                       new_list, new_n, &accepted);
    }

    return acks;
}

/* -------------------------------------------------------------------------
 * Catch-up, on a follower
 * ------------------------------------------------------------------------- */

/*
 * Pull a list newer than ours from peer and install it.  Returns true if one
 * was installed.
 */
static bool
pull_from(const PgbPeer *peer)
{
    PgbPeer    *list = palloc(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    int         n = 0;
    int64       term = 0;
    int64       version = 0;
    bool        installed = false;

    if (pgbully_fetch_membership(peer, &term, &version, list, &n) == PGB_RPC_OK &&
        n > 0)
    {
        LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
        if (pgbully_membership_newer(term, version, PgbCtl->member_term,
                                     PgbCtl->member_version))
        {
            pgbully_membership_install(term, version, list, n);
            installed = true;
        }
        LWLockRelease(PgbCtl->lock);
    }
    pfree(list);

    if (installed)
        pgb_log(LOG,
                (errmsg("pgbully: picked up membership version " INT64_FORMAT
                        " (term " INT64_FORMAT ") from node %d",
                        version, term, peer->node_id)));
    return installed;
}

/*
 * Pull a list newer than ours from peer, if it has one.  The worker calls
 * this when a peer refuses to follow it: if the peer's newer list leaves
 * this node out, the worker then stands down.
 */
bool
pgbully_membership_pull(const PgbPeer *peer)
{
    return pull_from(peer);
}

/*
 * Before the leader builds a membership change: take the newest list any
 * reachable member holds.  A node elected after missing the last change
 * would otherwise build on its old list, and the change -- carrying the new,
 * higher term -- would replace the newer list everywhere, undoing the change
 * it missed.  Membership changes are rare, so asking every member is cheap.
 */
void
pgbully_membership_leader_sync(void)
{
    PgbPeer    *peers = palloc(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    int         n;
    int32       my_id;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    n = PgbCtl->npeers;
    my_id = PgbCtl->my_node_id;
    memcpy(peers, PgbCtl->peers, sizeof(PgbPeer) * n);
    LWLockRelease(PgbCtl->lock);

    for (i = 0; i < n; i++)
    {
        if (!peers[i].in_use || peers[i].node_id == my_id)
            continue;
        CHECK_FOR_INTERRUPTS();
        (void) pull_from(&peers[i]);
    }
    pfree(peers);
}

/*
 * Run by the worker after rpc_heartbeat() has accepted a heartbeat carrying
 * a list other than ours, with the term and version of the leader's list.
 *
 * Behind the leader: pull its list, from the leader itself if we know how to
 * reach it, otherwise from any member that has it -- a member just added may
 * lead before we know its address.  Ahead of the leader: it was down when
 * the membership last changed, so hand it ours.
 */
void
pgbully_membership_on_heartbeat(int32 leader_id, int64 l_term, int64 l_version)
{
    PgbPeer    *peers;
    int         n;
    int64       term;
    int64       our_term;
    int64       our_version;
    int32       my_id;
    int         i;

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    my_id = PgbCtl->my_node_id;
    term = PgbCtl->term;
    our_term = PgbCtl->member_term;
    our_version = PgbCtl->member_version;
    LWLockRelease(PgbCtl->lock);

    if (leader_id == my_id ||
        (l_term == our_term && l_version == our_version))
        return;

    peers = palloc(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    n = copy_members(peers);
    LWLockRelease(PgbCtl->lock);

    if (pgbully_membership_newer(l_term, l_version, our_term, our_version))
    {
        bool        done = false;

        for (i = 0; i < n && !done; i++)
        {
            if (peers[i].node_id == leader_id)
                done = pull_from(&peers[i]);
        }
        for (i = 0; i < n && !done; i++)
        {
            CHECK_FOR_INTERRUPTS();
            if (peers[i].node_id != leader_id && peers[i].node_id != my_id)
                done = pull_from(&peers[i]);
        }
    }
    else
    {
        for (i = 0; i < n; i++)
        {
            bool        accepted = false;

            if (peers[i].node_id != leader_id)
                continue;
            if (pgbully_send_membership(&peers[i], term, our_term, our_version,
                                        peers, n, &accepted) == PGB_RPC_OK &&
                accepted)
                pgb_log(LOG,
                        (errmsg("pgbully: leader %d was behind; sent it "
                                "membership version " INT64_FORMAT,
                                leader_id, our_version)));
            break;
        }
    }
    pfree(peers);
}

/* -------------------------------------------------------------------------
 * Inbound RPC handlers
 * ------------------------------------------------------------------------- */

/*
 * rpc_membership_apply(sender_term, member_term, member_version,
 *                      node_ids integer[], conninfos text[],
 *                      sender_id) -> boolean
 *
 * Install the list if it is newer than ours and the sender is not a deposed
 * leader.  Returns true if this node now holds exactly that list, which is
 * what the leader counts towards its majority.
 *
 * The sender must be a member, or be named in the newer list it sends: a
 * leader added while this node was down is not in our list yet.  A node that
 * was removed is in neither.
 */
Datum
pgbully_rpc_membership_apply(PG_FUNCTION_ARGS)
{
    int64       sender_term = PG_GETARG_INT64(0);
    int64       term = PG_GETARG_INT64(1);
    int64       version = PG_GETARG_INT64(2);
    ArrayType  *ids_arr = PG_GETARG_ARRAYTYPE_P(3);
    ArrayType  *conn_arr = PG_GETARG_ARRAYTYPE_P(4);
    int32       sender_id = (PG_NARGS() > 5) ? PG_GETARG_INT32(5) : 0;
    Datum      *ids;
    bool       *ids_null;
    Datum      *conns;
    bool       *conns_null;
    int         nids;
    int         nconns;
    PgbPeer    *list;
    bool        holds = false;
    bool        installed = false;
    bool        wake = false;
    int         i;
    int         j;

    require_shmem();

    if (ARR_NDIM(ids_arr) > 1 || ARR_NDIM(conn_arr) > 1)
        ereport(ERROR,
                (errcode(ERRCODE_ARRAY_SUBSCRIPT_ERROR),
                 errmsg("membership arrays must be one-dimensional")));

    deconstruct_array(ids_arr, INT4OID, 4, true, TYPALIGN_INT,
                      &ids, &ids_null, &nids);
    deconstruct_array(conn_arr, TEXTOID, -1, false, TYPALIGN_INT,
                      &conns, &conns_null, &nconns);

    if (nids != nconns || nids == 0 || nids > PGBULLY_MAX_NODES)
        ereport(ERROR,
                (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                 errmsg("invalid membership list")));

    list = palloc0(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    for (i = 0; i < nids; i++)
    {
        char       *conn;

        if (ids_null[i] || conns_null[i] || DatumGetInt32(ids[i]) <= 0)
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("invalid membership list")));
        conn = TextDatumGetCString(conns[i]);
        if (conn[0] == '\0' || strlen(conn) >= PGBULLY_CONNINFO_LEN ||
            strchr(conn, '\n') != NULL)
            ereport(ERROR,
                    (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                     errmsg("invalid conninfo for node %d",
                            DatumGetInt32(ids[i]))));
        for (j = 0; j < i; j++)
        {
            if (list[j].node_id == DatumGetInt32(ids[i]))
                ereport(ERROR,
                        (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
                         errmsg("duplicate node id %d", list[j].node_id)));
        }
        list[i].node_id = DatumGetInt32(ids[i]);
        strlcpy(list[i].conninfo, conn, PGBULLY_CONNINFO_LEN);
        list[i].in_use = true;
    }

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    if (sender_id > 0 && sender_id != PgbCtl->my_node_id &&
        !pgbully_is_member(sender_id))
    {
        bool        named = false;

        if (pgbully_membership_newer(term, version, PgbCtl->member_term,
                                     PgbCtl->member_version))
        {
            for (i = 0; i < nids; i++)
                named = named || list[i].node_id == sender_id;
        }
        if (!named)
        {
            LWLockRelease(PgbCtl->lock);
            pgb_log(LOG,
                    (errmsg("pgbully: refusing membership from node %d, "
                            "which is not a member", sender_id)));
            PG_RETURN_BOOL(false);
        }
    }
    if (sender_term >= PgbCtl->term)
    {
        if (pgbully_membership_newer(term, version, PgbCtl->member_term,
                                     PgbCtl->member_version))
        {
            pgbully_membership_install(term, version, list, nids);
            installed = true;
            wake = true;
        }
        holds = (PgbCtl->member_term == term &&
                 PgbCtl->member_version == version);
    }
    LWLockRelease(PgbCtl->lock);

    if (installed)
        pgb_log(LOG,
                (errmsg("pgbully: installed membership version " INT64_FORMAT
                        " (term " INT64_FORMAT ") with %d node(s)",
                        version, term, nids)));
    if (wake && PgbCtl->worker_latch != NULL)
        SetLatch(PgbCtl->worker_latch);

    PG_RETURN_BOOL(holds);
}

/*
 * rpc_membership() -> setof (member_term, member_version, node_id, conninfo)
 *
 * This node's membership, for a follower catching up.
 */
Datum
pgbully_rpc_membership(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    PgbPeer    *peers;
    int         n;
    int64       term;
    int64       version;
    int         i;

    require_shmem();
    InitMaterializedSRF(fcinfo, 0);

    peers = palloc(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    term = PgbCtl->member_term;
    version = PgbCtl->member_version;
    n = copy_members(peers);
    LWLockRelease(PgbCtl->lock);

    for (i = 0; i < n; i++)
    {
        Datum       values[4];
        bool        nulls[4] = {false, false, false, false};

        values[0] = Int64GetDatum(term);
        values[1] = Int64GetDatum(version);
        values[2] = Int32GetDatum(peers[i].node_id);
        values[3] = CStringGetTextDatum(peers[i].conninfo);
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    }

    return (Datum) 0;
}
