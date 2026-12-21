/*-------------------------------------------------------------------------
 *
 * shmem.c
 *      Allocation and lifecycle of the pgBully shared control block.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <sys/stat.h>
#include <unistd.h>

#include "common/file_perm.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/lwlock.h"
#include "storage/shmem.h"
#include "miscadmin.h"

#include "compat.h"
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

/*
 * Build the path of one of pgBully's own files: in pgbully.data_dir if it is
 * set (a relative path is taken from the PostgreSQL data directory, which is
 * every process's working directory), else in the data directory itself.
 * buf must hold MAXPGPATH bytes.
 */
void
pgbully_data_path(char *buf, const char *file)
{
    if (pgbully_data_dir == NULL || pgbully_data_dir[0] == '\0')
        strlcpy(buf, file, MAXPGPATH);
    else
        snprintf(buf, MAXPGPATH, "%s/%s", pgbully_data_dir, file);
}

/* Create pgbully.data_dir if it is set and missing.  Postmaster only. */
static void
ensure_data_dir(void)
{
    struct stat st;

    if (pgbully_data_dir == NULL || pgbully_data_dir[0] == '\0')
        return;
    if (stat(pgbully_data_dir, &st) == 0)
    {
        if (!S_ISDIR(st.st_mode))
            ereport(WARNING,
                    (errmsg("pgbully: pgbully.data_dir \"%s\" is not a directory",
                            pgbully_data_dir)));
        return;
    }
    if (MakePGDirectory(pgbully_data_dir) != 0 && errno != EEXIST)
        ereport(WARNING,
                (errcode_for_file_access(),
                 errmsg("pgbully: could not create directory \"%s\": %m",
                        pgbully_data_dir)));
}

static int64
load_term(void)
{
    FILE       *f;
    long long   v = 0;
    char        path[MAXPGPATH];

    pgbully_data_path(path, PGBULLY_TERM_FILE);
    f = AllocateFile(path, "r");
    if (f == NULL)
        return 0;               /* first start, or never elected */
    if (fscanf(f, "%lld", &v) != 1 || v < 0)
    {
        ereport(LOG,
                (errmsg("pgbully: ignoring malformed file \"%s\"", path)));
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
    char        tmp[MAXPGPATH];
    char        path[MAXPGPATH];

    PgbCtl->term = term;

    pgbully_data_path(tmp, PGBULLY_TERM_TMP);
    pgbully_data_path(path, PGBULLY_TERM_FILE);
    f = fopen(tmp, "w");
    if (f == NULL)
    {
        ereport(LOG,
                (errcode_for_file_access(),
                 errmsg("pgbully: could not write file \"%s\": %m", tmp)));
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
                 errmsg("pgbully: could not write file \"%s\": %m", tmp)));
        unlink(tmp);
        return;
    }
    (void) durable_rename(tmp, path, LOG);
}

/*
 * The control block is followed by one int64 per backend: the lowest
 * key/value version that backend's open transaction has been issued, or 0.
 */
Size
pgbully_shmem_size(void)
{
    return add_size(MAXALIGN(sizeof(PgbShared)),
                    mul_size(MaxBackends, sizeof(int64)));
}

static int64 *
inflight_slots(void)
{
    return (int64 *) ((char *) PgbCtl + MAXALIGN(sizeof(PgbShared)));
}

static int64 *
my_inflight_slot(void)
{
    int         i = PGB_MY_BACKEND_INDEX();

    if (i < 0 || i >= MaxBackends)
        return NULL;
    return &inflight_slots()[i];
}

/* Record that this backend's transaction was issued version, if it is the first. */
void
pgbully_inflight_note(int64 version)
{
    int64      *slot = my_inflight_slot();

    if (slot != NULL && *slot == 0)
        *slot = version;
}

/* This backend's transaction has ended. */
void
pgbully_inflight_clear(void)
{
    int64      *slot = my_inflight_slot();

    if (slot != NULL)
        *slot = 0;
}

/*
 * The version the leader may advertise: one below the lowest version an
 * open transaction holds, or every version issued when none is open.  A
 * follower that catches up treats everything up to the advertised version as
 * settled, so a version whose transaction might still commit must not be
 * included -- its row is not yet visible to fetch.
 */
int64
pgbully_kv_advertised(void)
{
    int64      *slots = inflight_slots();
    int64       lowest = 0;
    int         i;

    for (i = 0; i < MaxBackends; i++)
    {
        if (slots[i] > 0 && (lowest == 0 || slots[i] < lowest))
            lowest = slots[i];
    }
    return lowest > 0 ? lowest - 1 : PgbCtl->kv_version;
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
        memset(PgbCtl, 0, pgbully_shmem_size());
        PgbCtl->magic = PGBULLY_SHMEM_MAGIC;
        PgbCtl->lock = &(GetNamedLWLockTranche(PGBULLY_LWLOCK_TRANCHE))->lock;
        PgbCtl->state = PGB_FOLLOWER;
        ensure_data_dir();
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
