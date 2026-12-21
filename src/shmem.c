/*-------------------------------------------------------------------------
 *
 * shmem.c
 *      Allocation and lifecycle of the pgBully shared control block.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <unistd.h>

#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/lwlock.h"
#include "storage/shmem.h"

#include "pgbully.h"

PgbShared *PgbCtl = NULL;

#define PGBULLY_LWLOCK_TRANCHE  "pgbully"

/*
 * The highest election term this node has seen, kept in the data directory.
 *
 * A node must never go back to a term it has already left.  If it did, a
 * restarted leader would come back behind its followers, announce itself at
 * the old term, accept writes, and have every push it sent ignored as coming
 * from a deposed leader until a heartbeat answer made it step down.  The
 * term changes only on an election or on hearing of a newer leader, so
 * writing it through each time is cheap.
 */
#define PGBULLY_TERM_FILE       "pgbully.term"
#define PGBULLY_TERM_TMP        "pgbully.term.tmp"

static int64
load_term(void)
{
    FILE       *f;
    long long   v = 0;

    f = AllocateFile(PGBULLY_TERM_FILE, "r");
    if (f == NULL)
        return 0;               /* first start, or never elected */
    if (fscanf(f, "%lld", &v) != 1 || v < 0)
    {
        ereport(LOG,
                (errmsg("pgbully: ignoring malformed file \"%s\"",
                        PGBULLY_TERM_FILE)));
        v = 0;
    }
    FreeFile(f);
    return (int64) v;
}

/*
 * Set the term and write it through to disk.  Caller must hold PgbCtl->lock
 * exclusively, which keeps concurrent writers from leaving an older term in
 * the file than the one in shared memory.  Never raises: a failure to save is
 * logged and the node carries on, as it would have before the term was
 * persisted at all.
 */
void
pgbully_set_term(int64 term)
{
    FILE       *f;
    bool        ok;

    PgbCtl->term = term;

    f = fopen(PGBULLY_TERM_TMP, "w");
    if (f == NULL)
    {
        ereport(LOG,
                (errcode_for_file_access(),
                 errmsg("pgbully: could not write file \"%s\": %m",
                        PGBULLY_TERM_TMP)));
        return;
    }
    ok = fprintf(f, INT64_FORMAT "\n", term) > 0 &&
        fflush(f) == 0 &&
        pg_fsync(fileno(f)) == 0;
    if (fclose(f) != 0)
        ok = false;
    if (!ok)
    {
        ereport(LOG,
                (errcode_for_file_access(),
                 errmsg("pgbully: could not write file \"%s\": %m",
                        PGBULLY_TERM_TMP)));
        unlink(PGBULLY_TERM_TMP);
        return;
    }
    (void) durable_rename(PGBULLY_TERM_TMP, PGBULLY_TERM_FILE, LOG);
}

Size
pgbully_shmem_size(void)
{
    return MAXALIGN(sizeof(PgbShared));
}

/*
 * Called from the shmem_request_hook (postmaster, PG15+).
 */
void
pgbully_shmem_request(void)
{
    RequestAddinShmemSpace(pgbully_shmem_size());
    RequestNamedLWLockTranche(PGBULLY_LWLOCK_TRANCHE, 1);
}

/*
 * Called from the shmem_startup_hook.  Initializes the control block the
 * first time and simply attaches on subsequent (re)attaches.
 */
void
pgbully_shmem_startup(void)
{
    bool        found;

    PgbCtl = NULL;

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);

    PgbCtl = (PgbShared *) ShmemInitStruct("pgbully",
                                           pgbully_shmem_size(),
                                           &found);

    if (!found)
    {
        memset(PgbCtl, 0, sizeof(PgbShared));
        PgbCtl->magic = PGBULLY_SHMEM_MAGIC;
        PgbCtl->lock = &(GetNamedLWLockTranche(PGBULLY_LWLOCK_TRANCHE))->lock;
        PgbCtl->state = PGB_FOLLOWER;
        PgbCtl->term = load_term();
        PgbCtl->leader_id = PGBULLY_NO_LEADER;
        PgbCtl->last_heartbeat = 0;
        PgbCtl->worker_latch = NULL;
        PgbCtl->worker_pid = 0;
    }

    LWLockRelease(AddinShmemInitLock);
}

/*
 * Attach to the already-initialized control block from a normal backend
 * (e.g. when an RPC or monitoring SQL function is invoked).  Returns false
 * if the extension was not preloaded.
 */
bool
pgbully_attach_shmem(void)
{
    bool        found;

    if (PgbCtl != NULL && PgbCtl->magic == PGBULLY_SHMEM_MAGIC)
        return true;

    LWLockAcquire(AddinShmemInitLock, LW_SHARED);
    PgbCtl = (PgbShared *) ShmemInitStruct("pgbully",
                                           pgbully_shmem_size(),
                                           &found);
    LWLockRelease(AddinShmemInitLock);

    if (!found || PgbCtl == NULL || PgbCtl->magic != PGBULLY_SHMEM_MAGIC)
    {
        PgbCtl = NULL;
        return false;
    }
    return true;
}
