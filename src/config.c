/*-------------------------------------------------------------------------
 *
 * config.c
 *      GUC definitions and parsing of the cluster membership settings.
 *
 * The membership a node starts with can be given in either of two forms.
 *
 * pgbully.nodes lists members by id:
 *
 *      <id>:<conninfo> [, <id>:<conninfo> ]...
 *
 * e.g.  pgbully.nodes = '1: host=10.0.0.1 port=5432 dbname=app,
 *                        2: host=10.0.0.2 port=5432 dbname=app,
 *                        3: host=10.0.0.3 port=5432 dbname=app'
 *
 * and this node is the one whose id is pgbully.node_id.
 *
 * pgbully.initial_cluster lists them by name, with pgbully.name saying which
 * one this node is:
 *
 *      [<id>:]<name>=<conninfo> [, [<id>:]<name>=<conninfo> ]...
 *
 * e.g.  pgbully.initial_cluster = 'db1=host=10.0.0.1 dbname=app,
 *                                  db2=host=10.0.0.2 dbname=app'
 *
 * Without explicit ids, members are numbered 1, 2, 3, ... in list order, so
 * every node must list them in the same order; a later entry outranks an
 * earlier one in elections.  Either every entry carries an id or none does.
 * The name is everything before the first '=', so it cannot contain '=',
 * ':' or ','.
 *
 * If both are set, pgbully.nodes wins.  pgbully.node_id, if set, wins over
 * the id pgbully.name maps to.  Either way the list only seeds the
 * membership: see membership.c.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "utils/guc.h"
#include "storage/lwlock.h"

#include "pgbully.h"

int     pgbully_node_id = 0;
char   *pgbully_nodes_raw = NULL;
int     pgbully_heartbeat_interval_ms = 1000;
int     pgbully_election_timeout_ms = 5000;
int     pgbully_connect_timeout_ms = 2000;
bool    pgbully_enabled = true;
int     pgbully_kv_write_timeout_ms = 5000;

char   *pgbully_name = NULL;
char   *pgbully_initial_cluster = NULL;
int     pgbully_initial_cluster_state = PGB_CLUSTER_NEW;
char   *pgbully_data_dir = NULL;
int     pgbully_log_level = PGB_LOG_INFO;

static const struct config_enum_entry cluster_state_options[] = {
    {"new", PGB_CLUSTER_NEW, false},
    {"existing", PGB_CLUSTER_EXISTING, false},
    {NULL, 0, false}
};

/* The names etcd uses, plus PostgreSQL's spelling of warn. */
static const struct config_enum_entry log_level_options[] = {
    {"debug", PGB_LOG_DEBUG, false},
    {"info", PGB_LOG_INFO, false},
    {"warn", PGB_LOG_WARNING, false},
    {"warning", PGB_LOG_WARNING, true},
    {"error", PGB_LOG_ERROR, false},
    {NULL, 0, false}
};

/*
 * Trim leading and trailing ASCII whitespace in place, returning a pointer
 * to the first non-space character.  Modifies the buffer.
 */
static char *
trim(char *s)
{
    char       *end;

    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r')
        s++;
    if (*s == '\0')
        return s;

    end = s + strlen(s) - 1;
    while (end > s && (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r'))
        *end-- = '\0';

    return s;
}

/*
 * Parse the pgbully.nodes string into an array of PgbPeer entries.
 *
 * Returns the number of peers parsed, or -1 on error (with *errmsg set to a
 * palloc'd message in the current memory context).  A return of 0 with no
 * error simply means an empty configuration.
 */
int
pgbully_parse_nodes(const char *raw, PgbPeer *out, int max, char **errmsg)
{
    char       *work;
    char       *saveptr = NULL;
    char       *tok;
    int         n = 0;

    if (errmsg)
        *errmsg = NULL;

    if (raw == NULL || raw[0] == '\0')
        return 0;

    work = pstrdup(raw);

    for (tok = strtok_r(work, ",", &saveptr);
         tok != NULL;
         tok = strtok_r(NULL, ",", &saveptr))
    {
        char       *entry = trim(tok);
        char       *colon;
        char       *idstr;
        char       *conn;
        long        id;
        char       *parse_end;
        int         i;

        if (*entry == '\0')
            continue;           /* tolerate trailing/extra commas */

        colon = strchr(entry, ':');
        if (colon == NULL)
        {
            if (errmsg)
                *errmsg = psprintf("missing ':' in node entry \"%s\"", entry);
            pfree(work);
            return -1;
        }

        *colon = '\0';
        idstr = trim(entry);
        conn = trim(colon + 1);

        errno = 0;
        id = strtol(idstr, &parse_end, 10);
        if (*parse_end != '\0' || idstr == parse_end || id <= 0 || id > PG_INT32_MAX)
        {
            if (errmsg)
                *errmsg = psprintf("invalid node id \"%s\"", idstr);
            pfree(work);
            return -1;
        }

        if (*conn == '\0')
        {
            if (errmsg)
                *errmsg = psprintf("empty conninfo for node %ld", id);
            pfree(work);
            return -1;
        }

        if (strlen(conn) >= PGBULLY_CONNINFO_LEN)
        {
            if (errmsg)
                *errmsg = psprintf("conninfo for node %ld is too long (max %d)",
                                   id, PGBULLY_CONNINFO_LEN - 1);
            pfree(work);
            return -1;
        }

        /* reject duplicate ids */
        for (i = 0; i < n; i++)
        {
            if (out[i].node_id == (int32) id)
            {
                if (errmsg)
                    *errmsg = psprintf("duplicate node id %ld", id);
                pfree(work);
                return -1;
            }
        }

        if (n >= max)
        {
            if (errmsg)
                *errmsg = psprintf("too many nodes (max %d)", max);
            pfree(work);
            return -1;
        }

        memset(&out[n], 0, sizeof(PgbPeer));
        out[n].node_id = (int32) id;
        strlcpy(out[n].conninfo, conn, PGBULLY_CONNINFO_LEN);
        out[n].in_use = true;
        out[n].reachable = false;
        out[n].last_seen = 0;
        n++;
    }

    pfree(work);
    return n;
}

/*
 * GUC check hook for pgbully.nodes: validate without mutating shared state.
 */
static bool
check_nodes(char **newval, void **extra, GucSource source)
{
    PgbPeer    *tmp;
    char       *err = NULL;
    int         rc;

    if (*newval == NULL || (*newval)[0] == '\0')
        return true;

    tmp = (PgbPeer *) palloc0(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    rc = pgbully_parse_nodes(*newval, tmp, PGBULLY_MAX_NODES, &err);
    pfree(tmp);

    if (rc < 0)
    {
        GUC_check_errdetail("%s", err ? err : "invalid pgbully.nodes value");
        return false;
    }
    return true;
}

/*
 * Parse pgbully.initial_cluster into PgbPeer entries, and the member names
 * into names[] if it is not NULL.  Same contract as pgbully_parse_nodes().
 */
int
pgbully_parse_initial_cluster(const char *raw, PgbPeer *out,
                              char (*names)[NAMEDATALEN], int max,
                              char **errmsg)
{
    char       *work;
    char       *saveptr = NULL;
    char       *tok;
    char      (*seen)[NAMEDATALEN];
    int         n = 0;
    int         explicit_ids = -1;  /* unknown until the first entry */

    if (errmsg)
        *errmsg = NULL;
    if (raw == NULL || raw[0] == '\0')
        return 0;

    work = pstrdup(raw);
    seen = palloc0(sizeof(*seen) * max);

#define IC_FAIL(...) \
    do { \
        if (errmsg) \
            *errmsg = psprintf(__VA_ARGS__); \
        pfree(work); \
        pfree(seen); \
        return -1; \
    } while (0)

    for (tok = strtok_r(work, ",", &saveptr);
         tok != NULL;
         tok = strtok_r(NULL, ",", &saveptr))
    {
        char       *entry = trim(tok);
        char       *eq;
        char       *colon;
        char       *name;
        char       *conn;
        long        id;
        int         i;

        if (*entry == '\0')
            continue;

        eq = strchr(entry, '=');
        if (eq == NULL)
            IC_FAIL("missing '=' in initial_cluster entry \"%s\"", entry);
        *eq = '\0';
        conn = trim(eq + 1);
        name = trim(entry);

        colon = strchr(name, ':');
        if (explicit_ids < 0)
            explicit_ids = (colon != NULL);
        else if (explicit_ids != (colon != NULL))
            IC_FAIL("either every initial_cluster entry has an id or none does");

        if (colon != NULL)
        {
            char       *idstr;
            char       *end;

            *colon = '\0';
            idstr = trim(name);
            name = trim(colon + 1);
            id = strtol(idstr, &end, 10);
            if (*end != '\0' || idstr == end || id <= 0 || id > PG_INT32_MAX)
                IC_FAIL("invalid node id \"%s\"", idstr);
        }
        else
            id = n + 1;

        if (*name == '\0')
            IC_FAIL("empty member name in initial_cluster");
        if (strlen(name) >= NAMEDATALEN)
            IC_FAIL("member name \"%s\" is too long", name);
        if (*conn == '\0')
            IC_FAIL("empty conninfo for member \"%s\"", name);
        if (strlen(conn) >= PGBULLY_CONNINFO_LEN)
            IC_FAIL("conninfo for member \"%s\" is too long (max %d)",
                    name, PGBULLY_CONNINFO_LEN - 1);
        if (n >= max)
            IC_FAIL("too many nodes (max %d)", max);

        for (i = 0; i < n; i++)
        {
            if (out[i].node_id == (int32) id)
                IC_FAIL("duplicate node id %ld", id);
            if (strcmp(seen[i], name) == 0)
                IC_FAIL("duplicate member name \"%s\"", name);
        }

        memset(&out[n], 0, sizeof(PgbPeer));
        out[n].node_id = (int32) id;
        strlcpy(out[n].conninfo, conn, PGBULLY_CONNINFO_LEN);
        out[n].in_use = true;
        strlcpy(seen[n], name, NAMEDATALEN);
        if (names)
            strlcpy(names[n], name, NAMEDATALEN);
        n++;
    }
#undef IC_FAIL

    pfree(work);
    pfree(seen);
    return n;
}

static bool
check_initial_cluster(char **newval, void **extra, GucSource source)
{
    PgbPeer    *tmp;
    char       *err = NULL;
    int         rc;

    if (*newval == NULL || (*newval)[0] == '\0')
        return true;

    tmp = (PgbPeer *) palloc0(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    rc = pgbully_parse_initial_cluster(*newval, tmp, NULL, PGBULLY_MAX_NODES,
                                       &err);
    pfree(tmp);

    if (rc < 0)
    {
        GUC_check_errdetail("%s", err ? err : "invalid pgbully.initial_cluster value");
        return false;
    }
    return true;
}

static bool
check_name(char **newval, void **extra, GucSource source)
{
    if (*newval != NULL && strpbrk(*newval, "=:, \t") != NULL)
    {
        GUC_check_errdetail("A member name cannot contain '=', ':', ',' or "
                            "white space.");
        return false;
    }
    return true;
}

/*
 * This node's id: pgbully.node_id if set, else the id pgbully.name has in
 * pgbully.initial_cluster, else 0.
 */
int32
pgbully_resolve_node_id(void)
{
    PgbPeer    *peers;
    char      (*names)[NAMEDATALEN];
    int32       id = 0;
    int         n;
    int         i;

    if (pgbully_name == NULL || pgbully_name[0] == '\0' ||
        pgbully_initial_cluster == NULL || pgbully_initial_cluster[0] == '\0')
        return pgbully_node_id;

    peers = palloc0(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    names = palloc0(sizeof(*names) * PGBULLY_MAX_NODES);
    n = pgbully_parse_initial_cluster(pgbully_initial_cluster, peers, names,
                                      PGBULLY_MAX_NODES, NULL);
    for (i = 0; i < n; i++)
    {
        if (strcmp(names[i], pgbully_name) == 0)
        {
            id = peers[i].node_id;
            break;
        }
    }
    pfree(peers);
    pfree(names);

    if (pgbully_node_id > 0)
    {
        if (id > 0 && id != pgbully_node_id)
            pgb_log(WARNING,
                    (errmsg("pgbully: pgbully.name \"%s\" is node %d in "
                            "pgbully.initial_cluster, but pgbully.node_id "
                            "is %d; using %d",
                            pgbully_name, id, pgbully_node_id,
                            pgbully_node_id)));
        return pgbully_node_id;
    }
    if (id == 0)
        pgb_log(WARNING,
                (errmsg("pgbully: pgbully.name \"%s\" is not listed in "
                        "pgbully.initial_cluster", pgbully_name)));
    return id;
}

/*
 * Publish the membership into shared memory.  Called by the worker at
 * startup and after a configuration reload, and by pgbully.init().
 *
 * pgbully.nodes or pgbully.initial_cluster only seeds the list.  Once the
 * leader has changed the membership at runtime the list lives in
 * pgbully.members (membership.c): a node that holds such a list keeps it,
 * and a node starting up reads it back from the file.  Only a node that has
 * never had its membership changed re-reads the configuration.
 *
 * A node seeded from configuration with pgbully.initial_cluster_state =
 * 'existing' is joining a running cluster: it waits for the leader's list
 * rather than electing itself.
 */
void
pgbully_load_peers(void)
{
    PgbPeer    *parsed;
    char       *err = NULL;
    int         n;
    int64       mterm = 0;
    int64       mversion = 0;
    bool        held;
    bool        joining = false;
    int32       my_id = pgbully_resolve_node_id();
    const char *source;

    if (PgbCtl == NULL)
        return;

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    held = (PgbCtl->member_term > 0 || PgbCtl->member_version > 0);
    if (held)
    {
        PgbCtl->my_node_id = my_id;
        mversion = PgbCtl->member_version;
    }
    LWLockRelease(PgbCtl->lock);

    if (held)
    {
        pgb_log(LOG,
                (errmsg("pgbully: keeping membership version " INT64_FORMAT
                        "; the configuration only seeds the initial list",
                        mversion)));
        return;
    }

    parsed = (PgbPeer *) palloc0(sizeof(PgbPeer) * PGBULLY_MAX_NODES);
    if (pgbully_membership_load(parsed, &n, &mterm, &mversion))
        source = "pgbully.members";
    else
    {
        if (pgbully_nodes_raw != NULL && pgbully_nodes_raw[0] != '\0')
        {
            source = "pgbully.nodes";
            n = pgbully_parse_nodes(pgbully_nodes_raw, parsed,
                                    PGBULLY_MAX_NODES, &err);
            if (n >= 0 && pgbully_initial_cluster != NULL &&
                pgbully_initial_cluster[0] != '\0')
                pgb_log(WARNING,
                        (errmsg("pgbully: both pgbully.nodes and "
                                "pgbully.initial_cluster are set; using "
                                "pgbully.nodes")));
        }
        else
        {
            source = "pgbully.initial_cluster";
            n = pgbully_parse_initial_cluster(pgbully_initial_cluster, parsed,
                                              NULL, PGBULLY_MAX_NODES, &err);
        }
        if (n < 0)
        {
            pgb_log(WARNING,
                    (errmsg("pgbully: ignoring invalid %s: %s",
                            source, err ? err : "parse error")));
            pfree(parsed);
            return;
        }
        mterm = 0;
        mversion = 0;
        joining = (pgbully_initial_cluster_state == PGB_CLUSTER_EXISTING);
    }

    LWLockAcquire(PgbCtl->lock, LW_EXCLUSIVE);
    memset(PgbCtl->peers, 0, sizeof(PgbCtl->peers));
    memcpy(PgbCtl->peers, parsed, sizeof(PgbPeer) * n);
    PgbCtl->npeers = n;
    PgbCtl->member_term = mterm;
    PgbCtl->member_version = mversion;
    PgbCtl->my_node_id = my_id;
    PgbCtl->joining = joining;
    LWLockRelease(PgbCtl->lock);

    pfree(parsed);

    pgb_log(LOG, (errmsg("pgbully: loaded %d cluster node(s) from %s, "
                         "this node is %d%s",
                         n, source, my_id,
                         joining ? ", joining an existing cluster" : "")));
}

void
pgbully_define_gucs(void)
{
    DefineCustomIntVariable("pgbully.node_id",
                            "Unique identifier of this node in the cluster.",
                            "Higher ids win elections. Must match an entry in "
                            "pgbully.nodes; 0 means take it from pgbully.name.",
                            &pgbully_node_id,
                            0, 0, PG_INT32_MAX,
                            PGC_POSTMASTER, 0,
                            NULL, NULL, NULL);

    DefineCustomStringVariable("pgbully.nodes",
                               "Cluster membership as \"id:conninfo, ...\".",
                               "Each entry maps a node id to a libpq conninfo "
                               "used to reach that node.",
                               &pgbully_nodes_raw,
                               "",
                               PGC_SIGHUP, 0,
                               check_nodes, NULL, NULL);

    DefineCustomIntVariable("pgbully.heartbeat_interval",
                            "Milliseconds between leader heartbeats.",
                            NULL,
                            &pgbully_heartbeat_interval_ms,
                            1000, 50, 600000,
                            PGC_SIGHUP, GUC_UNIT_MS,
                            NULL, NULL, NULL);

    DefineCustomIntVariable("pgbully.election_timeout",
                            "Milliseconds without a heartbeat before a follower "
                            "starts an election.",
                            NULL,
                            &pgbully_election_timeout_ms,
                            5000, 100, 3600000,
                            PGC_SIGHUP, GUC_UNIT_MS,
                            NULL, NULL, NULL);

    DefineCustomIntVariable("pgbully.connect_timeout",
                            "Milliseconds to wait when contacting a peer.",
                            NULL,
                            &pgbully_connect_timeout_ms,
                            2000, 100, 60000,
                            PGC_SIGHUP, GUC_UNIT_MS,
                            NULL, NULL, NULL);

    DefineCustomBoolVariable("pgbully.enabled",
                             "Whether the election worker actively participates.",
                             "When off, the worker idles and holds no leadership.",
                             &pgbully_enabled,
                             true,
                             PGC_SIGHUP, 0,
                             NULL, NULL, NULL);

    DefineCustomIntVariable("pgbully.kv_write_timeout",
                            "Milliseconds kv_put() and kv_delete() wait for a "
                            "majority of the nodes to hold a write.",
                            "When no majority confirms within this time the "
                            "call returns NULL: the write may still be applied. "
                            "0 does not wait for the peers at all.",
                            &pgbully_kv_write_timeout_ms,
                            5000, 0, 3600000,
                            PGC_USERSET, GUC_UNIT_MS,
                            NULL, NULL, NULL);

    DefineCustomStringVariable("pgbully.name",
                               "Name of this member in pgbully.initial_cluster.",
                               "Used to find this node's id when "
                               "pgbully.node_id is not set.",
                               &pgbully_name,
                               "",
                               PGC_POSTMASTER, 0,
                               check_name, NULL, NULL);

    DefineCustomStringVariable("pgbully.initial_cluster",
                               "Initial membership as \"[id:]name=conninfo, ...\".",
                               "Without ids, members are numbered 1, 2, 3, ... "
                               "in list order. Ignored if pgbully.nodes is set.",
                               &pgbully_initial_cluster,
                               "",
                               PGC_SIGHUP, 0,
                               check_initial_cluster, NULL, NULL);

    DefineCustomEnumVariable("pgbully.initial_cluster_state",
                             "Whether this node starts a new cluster or joins "
                             "a running one.",
                             "With \"existing\", a node with no saved "
                             "membership waits for the leader to add it "
                             "instead of electing itself.",
                             &pgbully_initial_cluster_state,
                             PGB_CLUSTER_NEW,
                             cluster_state_options,
                             PGC_POSTMASTER, 0,
                             NULL, NULL, NULL);

    DefineCustomStringVariable("pgbully.data_dir",
                               "Directory for pgBully's own files.",
                               "Holds pgbully.term and pgbully.members. Empty "
                               "means the data directory; a relative path is "
                               "taken from the data directory.",
                               &pgbully_data_dir,
                               "",
                               PGC_POSTMASTER, 0,
                               NULL, NULL, NULL);

    DefineCustomEnumVariable("pgbully.log_level",
                             "Which of pgBully's own messages are logged.",
                             "debug adds a line per worker cycle; warn and "
                             "error drop routine messages.",
                             &pgbully_log_level,
                             PGB_LOG_INFO,
                             log_level_options,
                             PGC_SIGHUP, 0,
                             NULL, NULL, NULL);

    MarkGUCPrefixReserved("pgbully");
}
