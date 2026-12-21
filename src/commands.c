/*-------------------------------------------------------------------------
 *
 * commands.c
 *      A record of recent commands, and the SQL functions that report on it.
 *
 * Every key/value write and membership change takes a command id when it
 * starts and records how it ended.  pgbully.get_command_status() lists the
 * most recent PGBULLY_MAX_COMMANDS of them, so a caller whose write was not
 * confirmed can find out what became of it rather than guessing from the
 * server log.
 *
 * pgbully.get_apply_queue_stats() reports on the path that applies rows
 * arriving from the leader.  pgBully applies each row in the call that
 * delivers it, so there is no queue to fill or drain: the depth is always
 * zero, nothing is ever dropped, and the interesting numbers are how many
 * rows arrived and how many were refused for a stale term.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "fmgr.h"
#include "funcapi.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "storage/lwlock.h"
#include "utils/builtins.h"

#include "compat.h"
#include "pgbully.h"

PG_FUNCTION_INFO_V1(pgbully_get_command_status);
PG_FUNCTION_INFO_V1(pgbully_get_apply_queue_stats);

/* Per-backend sequence used to build client ids. */
static int64 client_seq = 0;

static const char *
command_type_name(PgbCmdType type)
{
    switch (type)
    {
        case PGB_CMD_ADD_NODE:
            return "add_node";
        case PGB_CMD_REMOVE_NODE:
            return "remove_node";
        case PGB_CMD_KV_PUT:
            return "kv_put";
        case PGB_CMD_KV_DELETE:
            return "kv_delete";
        case PGB_CMD_KV_COMPACT:
            return "kv_compact";
        case PGB_CMD_KV_RESET:
            return "kv_reset";
        case PGB_CMD_LOG_APPEND:
            return "log_append";
        case PGB_CMD_LOG_COMMIT:
            return "log_commit";
        case PGB_CMD_LOG_APPLY:
            return "log_apply";
    }
    return "unknown";
}

static const char *
command_status_name(PgbCmdStatus status)
{
    switch (status)
    {
        case PGB_CMD_PENDING:
            return "pending";
        case PGB_CMD_PROPOSED:
            return "proposed";
        case PGB_CMD_APPLIED:
            return "applied";
        case PGB_CMD_FAILED:
            return "failed";
    }
    return "unknown";
}

static PgbCommand *
command_slot(int64 id)
{
    return &PgbCtl->commands[(id - 1) % PGBULLY_MAX_COMMANDS];
}

/*
 * Copy src into a fixed buffer of dstsize bytes, cutting it at a character
 * boundary so that a multibyte character is never split in half.
 */
static void
copy_clipped(char *dst, const char *src, size_t dstsize)
{
    int         len = pg_mbcliplen(src, strlen(src), (int) dstsize - 1);

    memcpy(dst, src, len);
    dst[len] = '\0';
}

/*
 * Record the start of a command and return its id.  key is NULL for a
 * membership change; node_id is 0 for a key/value command.  Shared memory
 * must already be attached.
 */
int64
pgbully_command_begin(PgbCmdType type, int32 node_id, const char *key)
{
    char        client_id[PGBULLY_CMD_CLIENT_LEN];
    PgbCommand *cmd;
    int64       id;

    snprintf(client_id, sizeof(client_id), "%d." INT64_FORMAT,
             MyProcPid, ++client_seq);

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    id = ++PgbCtl->last_command_id;
    cmd = command_slot(id);
    memset(cmd, 0, sizeof(PgbCommand));
    cmd->id = id;
    cmd->type = type;
    cmd->status = PGB_CMD_PENDING;
    cmd->node_id = node_id;
    if (key != NULL)
        copy_clipped(cmd->key, key, sizeof(cmd->key));
    strlcpy(cmd->client_id, client_id, sizeof(cmd->client_id));
    LWLockRelease(PgbCtl->lock);

    return id;
}

/*
 * Record how a command ended.  Does nothing if the slot has since been
 * reused by a newer command.
 */
void
pgbully_command_finish(int64 id, PgbCmdStatus status, const char *error)
{
    PgbCommand *cmd;

    if (id <= 0)
        return;

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    cmd = command_slot(id);
    if (cmd->id == id)
    {
        cmd->status = status;
        if (error != NULL)
            copy_clipped(cmd->error, error, sizeof(cmd->error));
    }
    LWLockRelease(PgbCtl->lock);
}

/*
 * Record the state of a key/value write: its status, a message (NULL clears
 * it), the version it took, how many nodes hold it and how many make a
 * majority.  Does nothing if the slot has since been reused.  Safe to call
 * from a transaction callback.
 */
void
pgbully_command_report(int64 id, PgbCmdStatus status, const char *message,
                       int64 version, int32 acked, int32 needed)
{
    PgbCommand *cmd;

    if (id <= 0)
        return;

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    cmd = command_slot(id);
    if (cmd->id == id)
    {
        cmd->status = status;
        if (message != NULL)
            copy_clipped(cmd->error, message, sizeof(cmd->error));
        else
            cmd->error[0] = '\0';
        cmd->version = version;
        cmd->acked = acked;
        cmd->needed = needed;
    }
    LWLockRelease(PgbCtl->lock);
}

/*
 * Mark a command failed with the message of the error being handled.  Call
 * from a PG_CATCH() block, passing the memory context that was current
 * before PG_TRY(); the caller re-throws afterwards.
 */
void
pgbully_command_fail_from_error(int64 id, MemoryContext cxt)
{
    MemoryContext ecxt = MemoryContextSwitchTo(cxt);
    ErrorData  *edata = CopyErrorData();

    MemoryContextSwitchTo(ecxt);
    pgbully_command_finish(id, PGB_CMD_FAILED, edata->message);
    FreeErrorData(edata);
}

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

/*
 * pgbully.get_command_status() -> set of
 *   (command_id, command_type, status, queued, node_id, key, client_id,
 *    error_message, version, acked, needed)
 *
 * The most recent commands on this node, oldest first.  queued is true while
 * a command is still pending.  version, acked and needed describe a
 * key/value write: the version it took, the nodes holding it -- the leader
 * included -- and the number that makes a majority.
 */
Datum
pgbully_get_command_status(PG_FUNCTION_ARGS)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    PgbCommand *snap;
    int64       last;
    int64       first;
    int64       id;

    require_shmem();

    InitMaterializedSRF(fcinfo, 0);

    snap = palloc(sizeof(PgbCommand) * PGBULLY_MAX_COMMANDS);

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    last = PgbCtl->last_command_id;
    memcpy(snap, PgbCtl->commands, sizeof(PgbCommand) * PGBULLY_MAX_COMMANDS);
    LWLockRelease(PgbCtl->lock);

    first = last - PGBULLY_MAX_COMMANDS + 1;
    if (first < 1)
        first = 1;

    for (id = first; id <= last; id++)
    {
        PgbCommand *cmd = &snap[(id - 1) % PGBULLY_MAX_COMMANDS];
        Datum       values[11];
        bool        nulls[11];

        if (cmd->id != id)
            continue;

        memset(nulls, 0, sizeof(nulls));
        values[0] = Int64GetDatum(cmd->id);
        values[1] = CStringGetTextDatum(command_type_name(cmd->type));
        values[2] = CStringGetTextDatum(command_status_name(cmd->status));
        values[3] = BoolGetDatum(cmd->status == PGB_CMD_PENDING);

        if (cmd->type == PGB_CMD_ADD_NODE || cmd->type == PGB_CMD_REMOVE_NODE)
            values[4] = Int32GetDatum(cmd->node_id);
        else
            nulls[4] = true;

        if (cmd->key[0] != '\0')
            values[5] = CStringGetTextDatum(cmd->key);
        else
            nulls[5] = true;

        values[6] = CStringGetTextDatum(cmd->client_id);

        if (cmd->error[0] != '\0')
            values[7] = CStringGetTextDatum(cmd->error);
        else
            nulls[7] = true;

        if (cmd->needed > 0)
        {
            values[8] = Int64GetDatum(cmd->version);
            values[9] = Int32GetDatum(cmd->acked);
            values[10] = Int32GetDatum(cmd->needed);
        }
        else
            nulls[8] = nulls[9] = nulls[10] = true;

        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    }

    pfree(snap);
    return (Datum) 0;
}

/*
 * pgbully.get_apply_queue_stats() -> one record.
 *
 * pgBully has no apply queue: a row from the leader is applied in the call
 * that delivers it.  The depth, capacity, drop counters and retry fields are
 * therefore always zero; entries_enqueued and entries_dequeued both count
 * rows that arrived, entries_rejected those refused for a stale term, and
 * command_queue_depth the commands on this node that are still pending.
 */
Datum
pgbully_get_apply_queue_stats(PG_FUNCTION_ARGS)
{
    TupleDesc   tupdesc;
    HeapTuple   tuple;
    Datum       values[12];
    bool        nulls[12];
    int64       received;
    int64       rejected;
    int64       applied_version;
    int32       pending = 0;
    int         i;

    require_shmem();

    if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
        ereport(ERROR,
                (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
                 errmsg("function returning record called in context "
                        "that cannot accept type record")));
    tupdesc = BlessTupleDesc(tupdesc);

    LWLockAcquire(PgbCtl->lock, LW_SHARED);
    received = PgbCtl->repl_received;
    rejected = PgbCtl->repl_rejected;
    applied_version = PgbCtl->kv_version;
    for (i = 0; i < PGBULLY_MAX_COMMANDS; i++)
    {
        if (PgbCtl->commands[i].id != 0 &&
            PgbCtl->commands[i].status == PGB_CMD_PENDING)
            pending++;
    }
    LWLockRelease(PgbCtl->lock);

    /*
     * Rows are applied in the call that delivers them, so nothing ever
     * waits or is dropped: depth and drops are truly zero.  There is no
     * queue to have a capacity and nothing is retried, so those columns are
     * NULL rather than a made-up number.
     */
    memset(nulls, 0, sizeof(nulls));
    values[0] = Int64GetDatum(0);           /* queue_depth */
    nulls[1] = true;                        /* queue_capacity */
    values[2] = Int64GetDatum(received);    /* entries_enqueued */
    values[3] = Int64GetDatum(received);    /* entries_dequeued */
    values[4] = Int64GetDatum(0);           /* dropped_queue_full */
    values[5] = Int64GetDatum(0);           /* dropped_too_large */
    values[6] = Int64GetDatum(0);           /* dropped_no_worker */
    values[7] = Int64GetDatum(rejected);    /* entries_rejected */
    values[8] = Int64GetDatum(applied_version);  /* last_applied_index */
    nulls[9] = true;                        /* retry_index */
    nulls[10] = true;                       /* retry_attempts */
    values[11] = Int32GetDatum(pending);    /* command_queue_depth */

    tuple = heap_form_tuple(tupdesc, values, nulls);
    PG_RETURN_DATUM(HeapTupleGetDatum(tuple));
}
