/* pgbully--2.0.sql */

-- Guard against loading the bare script.
\echo Use "CREATE EXTENSION pgbully" to load this file. \quit

CREATE SCHEMA IF NOT EXISTS pgbully;

-- ---------------------------------------------------------------------------
-- Inbound RPC handlers (called by peer nodes over libpq).
-- These are intentionally not exposed beyond the cluster operator / peers.
-- ---------------------------------------------------------------------------
CREATE FUNCTION pgbully.rpc_ping()
    RETURNS integer
    AS 'MODULE_PATHNAME', 'pgbully_rpc_ping'
    LANGUAGE C;

CREATE FUNCTION pgbully.rpc_election(from_id integer)
    RETURNS integer
    AS 'MODULE_PATHNAME', 'pgbully_rpc_election'
    LANGUAGE C STRICT;

CREATE FUNCTION pgbully.rpc_coordinator(leader_id integer, term bigint,
                                        member_term bigint DEFAULT 0,
                                        member_version bigint DEFAULT 0)
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_rpc_coordinator'
    LANGUAGE C STRICT;

CREATE FUNCTION pgbully.rpc_heartbeat(leader_id integer, term bigint,
                                      kv_version bigint DEFAULT 0,
                                      log_index bigint DEFAULT 0,
                                      member_term bigint DEFAULT 0,
                                      member_version bigint DEFAULT 0)
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_rpc_heartbeat'
    LANGUAGE C;

-- sender_id, on this and the other data and membership handlers, is the
-- calling node's id.  A sender that is not a member is refused.  0 means the
-- caller is too old to say, and is let through.
CREATE FUNCTION pgbully.rpc_kv_apply(key text, value text, deleted boolean,
                                     version bigint, term bigint,
                                     sender_id integer DEFAULT 0)
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_rpc_kv_apply'
    LANGUAGE C;

-- Hold an uncommitted write, invisible, until the leader commits or discards
-- it.  Returns this node's term, or NULL if the row predates a reset here or
-- the sender is not a member.
CREATE FUNCTION pgbully.rpc_kv_stage(key text, value text, deleted boolean,
                                     version bigint, term bigint,
                                     sender_id integer DEFAULT 0)
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_rpc_kv_stage'
    LANGUAGE C;

CREATE FUNCTION pgbully.rpc_kv_discard(key text, version bigint,
                                       sender_id integer DEFAULT 0)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_rpc_kv_discard'
    LANGUAGE C STRICT;

-- term is the term each row was written in.  A row with an empty key is a
-- marker: deleted, a reset made at that version; not deleted, the leader
-- reconciled its store with its peers at that version, so a follower checks
-- its own store against it again.
CREATE FUNCTION pgbully.rpc_kv_since(from_version bigint,
    OUT key      text,
    OUT value    text,
    OUT deleted  boolean,
    OUT version  bigint,
    OUT term     bigint)
    RETURNS SETOF record
    AS 'MODULE_PATHNAME', 'pgbully_rpc_kv_since'
    LANGUAGE C STRICT;

-- A follower asking the leader to merge the members' stores into its own,
-- once per term, before the follower makes its store match the leader's.
-- history_term and version describe the caller's store: the highest term,
-- and the highest version, of the rows it holds.  A caller whose store is newer than the leader's makes the leader
-- merge again.  Returns the leader's term, or NULL if this node does not
-- lead or the sender is not a member.
CREATE FUNCTION pgbully.rpc_kv_reconcile(history_term bigint, version bigint,
                                         sender_id integer DEFAULT 0)
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_rpc_kv_reconcile'
    LANGUAGE C STRICT;

-- prev_term is the term of the sender's entry at log_index - 1: the entry is
-- taken only if this node holds that entry too, so that every node that takes
-- an entry holds the same log up to it.  -1 skips the check.
CREATE FUNCTION pgbully.rpc_log_apply(log_index bigint, term bigint, data text,
                                      commit_index bigint, leader_term bigint,
                                      sender_id integer DEFAULT 0,
                                      prev_term bigint DEFAULT -1)
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_rpc_log_apply'
    LANGUAGE C STRICT;

CREATE FUNCTION pgbully.rpc_log_since(from_index bigint,
    OUT log_index bigint,
    OUT term      bigint,
    OUT data      text,
    OUT committed boolean)
    RETURNS SETOF record
    AS 'MODULE_PATHNAME', 'pgbully_rpc_log_since'
    LANGUAGE C STRICT;

-- ---------------------------------------------------------------------------
-- Membership propagation (called by peer nodes over libpq).
--
-- The leader pushes each new membership list with rpc_membership_apply(); a
-- follower whose list is older than the one the leader advertises on its
-- heartbeat pulls it with rpc_membership().
-- ---------------------------------------------------------------------------
CREATE FUNCTION pgbully.rpc_membership_apply(sender_term bigint,
                                             member_term bigint,
                                             member_version bigint,
                                             node_ids integer[],
                                             conninfos text[],
                                             sender_id integer DEFAULT 0)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_rpc_membership_apply'
    LANGUAGE C STRICT;

CREATE FUNCTION pgbully.rpc_membership(
    OUT member_term    bigint,
    OUT member_version bigint,
    OUT node_id        integer,
    OUT conninfo       text)
    RETURNS SETOF record
    AS 'MODULE_PATHNAME', 'pgbully_rpc_membership'
    LANGUAGE C;

-- ---------------------------------------------------------------------------
-- Public monitoring / control surface.
-- ---------------------------------------------------------------------------
CREATE FUNCTION pgbully.node_id()
    RETURNS integer
    AS 'MODULE_PATHNAME', 'pgbully_my_node_id'
    LANGUAGE C;

CREATE FUNCTION pgbully.leader()
    RETURNS integer
    AS 'MODULE_PATHNAME', 'pgbully_leader'
    LANGUAGE C;

CREATE FUNCTION pgbully.is_leader()
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_is_leader'
    LANGUAGE C;

CREATE FUNCTION pgbully.term()
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_term'
    LANGUAGE C;

CREATE FUNCTION pgbully.state()
    RETURNS text
    AS 'MODULE_PATHNAME', 'pgbully_state'
    LANGUAGE C;

CREATE FUNCTION pgbully.force_election()
    RETURNS void
    AS 'MODULE_PATHNAME', 'pgbully_force_election'
    LANGUAGE C;

CREATE FUNCTION pgbully.status(
    OUT node_id            integer,
    OUT state              text,
    OUT is_leader          boolean,
    OUT leader_id          integer,
    OUT term               bigint,
    OUT heartbeat_age_ms   bigint,
    OUT num_nodes          integer,
    OUT elections_started  bigint,
    OUT elections_won      bigint,
    OUT heartbeats_recv    bigint,
    OUT coordinators_recv  bigint)
    RETURNS record
    AS 'MODULE_PATHNAME', 'pgbully_status'
    LANGUAGE C;

CREATE FUNCTION pgbully.peers(
    OUT node_id    integer,
    OUT conninfo   text,
    OUT is_self    boolean,
    OUT is_leader  boolean,
    OUT reachable  boolean,
    OUT last_seen  timestamptz)
    RETURNS SETOF record
    AS 'MODULE_PATHNAME', 'pgbully_peers'
    LANGUAGE C;

-- Convenience view over the cluster membership.
CREATE VIEW pgbully.cluster AS
    SELECT node_id, is_self, is_leader, reachable, last_seen, conninfo
    FROM pgbully.peers()
    ORDER BY node_id;

-- ===========================================================================
-- Cluster-manager API
--
-- Everything above is pgBully's native surface, shaped around the Bully
-- algorithm.  What follows is the vendor-neutral function and view set that
-- cluster managers and control planes expect from any PostgreSQL consensus
-- backend, so an application written against that interface runs on pgBully
-- without changes:
--
--      pgbully.get_cluster_status()   one row of cluster state
--      pgbully.get_nodes()            membership as (id, address, port)
--      pgbully.member_list            etcd-style member listing
--      pgbully.cluster_state          shared-memory state as a view
--
-- The interface also covers a key/value store and log replication; both are
-- defined further down, with weaker guarantees than a consensus backend's
-- (see docs/concepts/replication.md).
-- ===========================================================================

-- ===========================================================================
-- Core cluster functions
-- ===========================================================================

-- Initialize pgbully from its GUCs (re-reads pgbully.nodes, wakes the worker).
CREATE FUNCTION pgbully.init()
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_compat_init'
    LANGUAGE C;

/*
 * Add a node to the cluster.  The address and port are turned into a libpq
 * conninfo, reusing the dbname/user already in effect for the cluster.
 *
 * Leader only.  The new membership is saved in the data directory, pushed
 * to every member, and true is returned once a majority holds it.
 * pgbully.nodes only seeds the list a node starts with.
 */
CREATE FUNCTION pgbully.add_node(node_id integer, address text, port integer)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_add_node'
    LANGUAGE C STRICT;

-- Remove a node from the cluster (leader only; see pgbully.add_node).
CREATE FUNCTION pgbully.remove_node(node_id integer)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_remove_node'
    LANGUAGE C STRICT;

-- Cluster status, one row.
CREATE FUNCTION pgbully.get_cluster_status()
    RETURNS TABLE(
        node_id             integer,
        current_term        bigint,
        leader_id           bigint,
        state               text,
        num_nodes           integer,
        messages_processed  bigint,
        heartbeats_sent     bigint,
        elections_triggered bigint)
    AS 'MODULE_PATHNAME', 'pgbully_get_cluster_status_table'
    LANGUAGE C;

-- Membership, one row per node.  address and port come from each peer's
-- conninfo, with libpq's own defaults applied.
CREATE FUNCTION pgbully.get_nodes()
    RETURNS TABLE(
        node_id    integer,
        address    text,
        port       integer,
        is_leader  boolean)
    AS 'MODULE_PATHNAME', 'pgbully_get_nodes_table'
    LANGUAGE C;

-- Membership as JSON, in the shape the etcd-compatible views consume.
-- pgbully.get_nodes_json() is the preferred spelling; the _from_raft() name
-- is kept because the interface specifies it, and is the same function.
CREATE FUNCTION pgbully.get_nodes_from_raft()
    RETURNS text
    AS 'MODULE_PATHNAME', 'pgbully_get_nodes_json'
    LANGUAGE C;

CREATE FUNCTION pgbully.get_nodes_json()
    RETURNS text
    AS 'MODULE_PATHNAME', 'pgbully_get_nodes_json'
    LANGUAGE C;

-- Background worker state: RUNNING or STOPPED.
CREATE FUNCTION pgbully.get_worker_state()
    RETURNS text
    AS 'MODULE_PATHNAME', 'pgbully_get_worker_state'
    LANGUAGE C;

-- Version string, e.g. "pgbully-1.1".
CREATE FUNCTION pgbully.get_version()
    RETURNS text
    AS 'MODULE_PATHNAME', 'pgbully_get_version'
    LANGUAGE C;

-- Self-check: shared memory attached, node id set, node listed in the cluster.
CREATE FUNCTION pgbully.test()
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_compat_test'
    LANGUAGE C;

-- Verbose worker logging on/off.
CREATE FUNCTION pgbully.set_debug(enabled boolean)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_set_debug'
    LANGUAGE C STRICT;

-- Current leader id; 0 when none is known, as the interface specifies.
-- The native pgbully.leader() returns NULL in that case instead.
CREATE FUNCTION pgbully.get_leader()
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_get_leader_id'
    LANGUAGE C;

-- Current term.
CREATE FUNCTION pgbully.get_term()
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_term'
    LANGUAGE C;

-- Pending configuration commands.  pgBully applies membership changes
-- synchronously, so this is always empty.
CREATE FUNCTION pgbully.get_queue_status()
    RETURNS TABLE(
        cmd_position  integer,
        command_type  integer,
        node_id       integer,
        address       text,
        port          integer,
        log_data      text)
    AS 'MODULE_PATHNAME', 'pgbully_get_queue_status'
    LANGUAGE C;

-- Recent key/value writes and membership changes on this node, and how each
-- one ended: pending, proposed (sent, outcome unconfirmed), applied or failed.
-- For a key/value write, version is the version it took, acked the nodes
-- holding it (the leader included) and needed the number that is a majority.
CREATE FUNCTION pgbully.get_command_status()
    RETURNS TABLE(
        command_id     bigint,
        command_type   text,
        status         text,
        queued         boolean,
        node_id        integer,
        key            text,
        client_id      text,
        error_message  text,
        version        bigint,
        acked          integer,
        needed         integer)
    AS 'MODULE_PATHNAME', 'pgbully_get_command_status'
    LANGUAGE C;

-- Health of the path that applies rows arriving from the leader.  pgBully
-- applies each row in the call that delivers it, so the queue fields are
-- always zero.
CREATE FUNCTION pgbully.get_apply_queue_stats(
    OUT queue_depth          bigint,
    OUT queue_capacity       integer,
    OUT entries_enqueued     bigint,
    OUT entries_dequeued     bigint,
    OUT dropped_queue_full   bigint,
    OUT dropped_too_large    bigint,
    OUT dropped_no_worker    bigint,
    OUT entries_rejected     bigint,
    OUT last_applied_index   bigint,
    OUT retry_index          bigint,
    OUT retry_attempts       bigint,
    OUT command_queue_depth  integer)
    RETURNS record
    AS 'MODULE_PATHNAME', 'pgbully_get_apply_queue_stats'
    LANGUAGE C;

-- ===========================================================================
-- etcd-compatible views
-- ===========================================================================

-- 'etcdctl member list'
CREATE VIEW pgbully.member_list AS
SELECT
    (node->>'id')::text AS "memberID",
    (node->>'address')::text AS "peerURLs",
    (node->>'address')::text AS "clientURLs",
    CASE
        WHEN (node->>'active')::boolean = false THEN 'unavailable'
        WHEN (node->>'id')::int = pgbully.get_leader() THEN 'leader'
        ELSE 'follower'
    END AS "status"
FROM json_array_elements(pgbully.get_nodes_from_raft()::json) AS node
ORDER BY (node->>'id')::int;

-- Same, built from the table-returning function instead of the JSON one.
CREATE VIEW pgbully.member_list_legacy AS
SELECT
    node_id::text AS "memberID",
    address || ':' || port::text AS "peerURLs",
    address || ':' || port::text AS "clientURLs",
    CASE WHEN is_leader THEN 'leader' ELSE 'follower' END AS "status"
FROM pgbully.get_nodes()
ORDER BY node_id;

-- 'etcdctl endpoint status'
CREATE VIEW pgbully.endpoint_status AS
SELECT
    n.address || ':' || n.port::text AS "endpoint",
    CASE WHEN n.is_leader THEN 'true' ELSE 'false' END AS "isLeader",
    c.current_term::text AS "raftTerm",
    c.messages_processed::text AS "raftIndex",
    c.messages_processed::text AS "raftAppliedIndex",
    '0' AS "dbSize",
    c.leader_id::text AS "leader",
    c.elections_triggered::text AS "leaderIndex",
    current_setting('pgbully.heartbeat_interval', true) AS "uptime"
FROM pgbully.get_nodes() n,
     LATERAL (SELECT * FROM pgbully.get_cluster_status()) c
ORDER BY n.node_id;

-- 'etcdctl endpoint health'
CREATE VIEW pgbully.endpoint_health AS
SELECT
    address || ':' || port::text AS "endpoint",
    CASE WHEN is_leader THEN 'true' ELSE 'false' END AS "health",
    CASE WHEN is_leader THEN 'true' ELSE 'false' END AS "took"
FROM pgbully.get_nodes()
ORDER BY node_id;

-- 'etcdctl cluster-health'
CREATE VIEW pgbully.cluster_health AS
SELECT
    'cluster is healthy' AS "member",
    CASE WHEN is_leader THEN 'true' ELSE 'false' END AS "isLeader",
    'false' AS "isLearner",
    'true' AS "health"
FROM pgbully.get_nodes();

-- etcd-style cluster information
CREATE VIEW pgbully.cluster_info AS
SELECT
    c.current_term::text AS "clusterID",
    c.num_nodes::text AS "memberCount",
    c.leader_id::text AS "leader",
    c.state AS "raftTerm",
    c.messages_processed::text AS "raftIndex",
    c.heartbeats_sent::text AS "raftAppliedIndex"
FROM pgbully.get_cluster_status() c;

CREATE VIEW pgbully.member_details AS
SELECT
    node_id::text AS "ID",
    'pgbully' AS "Name",
    address || ':' || port::text AS "PeerURLs",
    address || ':' || port::text AS "ClientURLs",
    CASE WHEN is_leader THEN 'true' ELSE 'false' END AS "IsLeader",
    'false' AS "IsLearner"
FROM pgbully.get_nodes()
ORDER BY node_id;

CREATE VIEW pgbully.auth_status AS
SELECT
    'true' AS "enabled",
    'false' AS "revision"
WHERE pgbully.is_leader();

CREATE VIEW pgbully.alarm_list AS
SELECT
    'NONE' AS "alarm",
    node_id::text AS "memberID"
FROM pgbully.get_nodes();

-- ===========================================================================
-- Unqualified views
-- ===========================================================================

-- Core cluster state, read from shared memory.
CREATE VIEW pgbully.cluster_state AS
SELECT
    c.leader_id,
    c.current_term,
    c.state,
    c.num_nodes,
    c.messages_processed,
    c.heartbeats_sent,
    c.elections_triggered,
    n.node_id,
    n.address,
    n.port,
    pgbully.get_worker_state() AS worker_status,
    (pgbully.get_worker_state() = 'RUNNING') AS initialized,
    (c.leader_id = n.node_id) AS is_leader
FROM pgbully.get_cluster_status() c
JOIN pgbully.get_nodes() n ON n.node_id = c.node_id;

CREATE VIEW pgbully.worker_status AS
SELECT
    pgbully.get_worker_state() AS worker_state,
    (pgbully.get_worker_state() = 'RUNNING') AS is_running;

CREATE VIEW pgbully.cluster_overview AS
SELECT
    c.worker_status AS worker_state,
    c.leader_id,
    c.current_term,
    c.state,
    c.is_leader,
    c.num_nodes,
    c.messages_processed
FROM pgbully.cluster_state c;

CREATE VIEW pgbully.nodes AS
SELECT
    n.node_id,
    n.address,
    n.port,
    n.is_leader,
    c.current_term,
    c.state
FROM pgbully.get_nodes() n,
     LATERAL (SELECT * FROM pgbully.get_cluster_status()) c;


-- ===========================================================================
-- Key/value store
--
-- Leader-owned and replicated: writes are accepted only on the leader,
-- stamped with the current term and the next version, held on the peers
-- (pending, invisible) before the call returns, and made visible there when
-- the leader's transaction commits.  kv_put() and kv_delete() report whether
-- a majority held the write.  A follower that fell behind pulls what it
-- missed before answering a read, so a node that was down heals itself once
-- it is back.
--
-- This is not a quorum store.  A write is durable on the leader, but
-- elections never look at who holds what, so a partition can strand recent
-- writes on the side that loses the election.  It is meant for cluster-scoped configuration that
-- every node should be able to read locally -- not for data you cannot lose.
-- ===========================================================================

CREATE TABLE pgbully.kv (
    key         text PRIMARY KEY,
    value       text,
    deleted     boolean     NOT NULL DEFAULT false,
    version     bigint      NOT NULL,
    term        bigint      NOT NULL DEFAULT 0,
    updated_at  timestamptz NOT NULL DEFAULT now()
);

-- Catch-up reads the table in version order.
CREATE INDEX kv_version_idx ON pgbully.kv (version);

SELECT pg_catalog.pg_extension_config_dump('pgbully.kv', '');

-- Replication state that must outlive the rows.  kv_reset(), kv_compact() and
-- kv_delete_local() remove rows, and record here the highest version they
-- remove; without that a restart would seed the version counter from what is
-- left and reuse numbers the followers already hold.  Ordinary writes do not
-- touch it, so that they do not queue on its one row.  One row at most.
CREATE TABLE pgbully.kv_state (
    id          boolean     PRIMARY KEY DEFAULT true CHECK (id),
    high_water  bigint      NOT NULL DEFAULT 0,
    synced      bigint      NOT NULL DEFAULT 0,
    reset_version bigint    NOT NULL DEFAULT 0
);

SELECT pg_catalog.pg_extension_config_dump('pgbully.kv_state', '');

-- Writes the leader has sent but not yet committed, held here until its
-- commit makes them visible in pgbully.kv or its rollback discards them.  No
-- read looks at this table.  Transient, so not dumped.
CREATE TABLE pgbully.kv_pending (
    key         text        NOT NULL,
    value       text,
    deleted     boolean     NOT NULL DEFAULT false,
    version     bigint      NOT NULL,
    term        bigint      NOT NULL,
    held_at     timestamptz NOT NULL DEFAULT now(),
    PRIMARY KEY (key, version)
);

COMMENT ON TABLE pgbully.kv IS
    'Replicated key/value rows. Tombstones (deleted = true) are kept so that '
    'deletions replicate; pgbully.kv_compact() clears them.';

-- Store a key.  Leader only; raises on a follower, naming the leader.  True
-- once a majority of the nodes holds the write, NULL if that is not confirmed
-- within pgbully.kv_write_timeout, false if the write was rejected.
CREATE FUNCTION pgbully.kv_put(key text, value text)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_kv_put'
    LANGUAGE C;

-- Read a key from this node.  NULL if absent.
CREATE FUNCTION pgbully.kv_get(key text)
    RETURNS text
    AS 'MODULE_PATHNAME', 'pgbully_kv_get'
    LANGUAGE C STRICT;

-- Delete a key.  Leader only.  Returns false if it was not there, and
-- otherwise answers like kv_put().
CREATE FUNCTION pgbully.kv_delete(key text)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_kv_delete'
    LANGUAGE C;

CREATE FUNCTION pgbully.kv_exists(key text)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_kv_exists'
    LANGUAGE C STRICT;

-- The live keys, as a JSON array.
CREATE FUNCTION pgbully.kv_list_keys()
    RETURNS text
    AS 'MODULE_PATHNAME', 'pgbully_kv_list_keys'
    LANGUAGE C;

CREATE FUNCTION pgbully.kv_get_stats()
    RETURNS TABLE(
        num_entries         integer,
        total_operations    bigint,
        last_applied_index  bigint,
        puts                bigint,
        deletes             bigint,
        gets                bigint,
        active_entries      integer,
        deleted_entries     integer)
    AS 'MODULE_PATHNAME', 'pgbully_kv_get_stats'
    LANGUAGE C;

-- Drop tombstones. Leader only.
CREATE FUNCTION pgbully.kv_compact()
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_kv_compact'
    LANGUAGE C;

-- Empty the store on every reachable node. Leader only.
CREATE FUNCTION pgbully.kv_reset()
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_kv_reset'
    LANGUAGE C;

-- Change this node's copy only: no leader, no peers, no new version.  The
-- next write of the same key from the leader replaces it.
CREATE FUNCTION pgbully.kv_put_local(key text, value text)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_kv_put_local'
    LANGUAGE C STRICT;

-- Remove this node's copy only.  True if the key was live here.
CREATE FUNCTION pgbully.kv_delete_local(key text)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_kv_delete_local'
    LANGUAGE C STRICT;

-- Pull from the leader now instead of waiting for the next read.  Returns the
-- version this node ends up at.
CREATE FUNCTION pgbully.kv_sync()
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_kv_sync'
    LANGUAGE C;

-- Store health, in the shape the cluster-manager interface expects.
CREATE VIEW pgbully.kv_store_status AS
SELECT
    s.num_entries,
    s.active_entries,
    s.deleted_entries,
    s.total_operations,
    s.puts,
    s.gets,
    s.deletes,
    s.last_applied_index,
    CASE
        WHEN s.num_entries = 0 THEN 'EMPTY'
        WHEN s.deleted_entries > s.active_entries THEN 'NEEDS_COMPACTION'
        ELSE 'HEALTHY'
    END AS status
FROM pgbully.kv_get_stats() s;

-- etcd-style one-row summary.
CREATE VIEW pgbully.kv_status AS
SELECT
    'pgbully' AS "key",
    s.active_entries::text AS "value",
    s.last_applied_index::text AS "version",
    '0' AS "create_revision",
    s.last_applied_index::text AS "mod_revision"
FROM pgbully.kv_get_stats() s;

-- 'etcdctl endpoint hashkv': a checksum of this node's live key/value rows.
-- Two nodes holding the same keys and values report the same hash, whatever
-- order the rows arrived in, so comparing it across nodes shows whether a
-- follower has caught up.
CREATE VIEW pgbully.endpoint_hashkv AS
SELECT
    (SELECT n.address || ':' || n.port::text
       FROM pgbully.get_nodes() n
      WHERE n.node_id = pgbully.node_id()) AS "endpoint",
    md5(coalesce(
        (SELECT string_agg(md5(k.key) || ':' || coalesce(md5(k.value), 'null'),
                           ',' ORDER BY k.key)
           FROM pgbully.kv k
          WHERE NOT k.deleted),
        '')) AS "hash",
    s.last_applied_index::text AS "hash_revision"
FROM pgbully.kv_get_stats() s;

-- 'etcdctl snapshot status'.  pgBully keeps no snapshot files: the table is
-- the snapshot, so this describes the store as it stands on this node.
CREATE VIEW pgbully.snapshot_status AS
SELECT
    h.hash AS "hash",
    h.hash_revision AS "revision",
    s.active_entries::text AS "total_key",
    pg_catalog.pg_total_relation_size('pgbully.kv'::regclass)::text AS "total_size",
    pgbully.get_version() AS "version"
FROM pgbully.endpoint_hashkv h, pgbully.kv_get_stats() s;

-- 'etcdctl watch' status.  pgBully has no watches, so the view is always
-- empty; it exists so that clients querying it get no rows, not an error.
CREATE VIEW pgbully.watch_status AS
SELECT
    NULL::text AS "watcher_id",
    NULL::text AS "is_active",
    NULL::text AS "watch_count",
    NULL::text AS "watch_pending"
WHERE false;

-- ---------------------------------------------------------------------------
-- Replicated log.  Leader-owned and ordered; see docs/concepts/replication.md
-- for what a committed entry does and does not promise.
-- ---------------------------------------------------------------------------
CREATE TABLE pgbully.log (
    log_index   bigint      PRIMARY KEY CHECK (log_index > 0),
    term        bigint      NOT NULL,
    data        text        NOT NULL,
    committed   boolean     NOT NULL DEFAULT false,
    applied     boolean     NOT NULL DEFAULT false,
    created_at  timestamptz NOT NULL DEFAULT now()
);

CREATE TABLE pgbully.log_state (
    id            boolean   PRIMARY KEY DEFAULT true CHECK (id),
    applied_index bigint    NOT NULL DEFAULT 0
);

SELECT pg_catalog.pg_extension_config_dump('pgbully.log', '');
SELECT pg_catalog.pg_extension_config_dump('pgbully.log_state', '');

-- Append an entry in the current term.  Leader only.  true once a majority
-- holds it; NULL if a majority did not confirm it in time.
CREATE FUNCTION pgbully.replicate_entry(entry_data text)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_replicate_entry'
    LANGUAGE C STRICT;

-- Append an entry under an explicit term.  Leader only.
CREATE FUNCTION pgbully.log_append(term bigint, data text)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_log_append'
    LANGUAGE C STRICT;

CREATE FUNCTION pgbully.log_commit(index bigint)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_log_commit'
    LANGUAGE C STRICT;

CREATE FUNCTION pgbully.log_apply(index bigint)
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_log_apply'
    LANGUAGE C STRICT;

CREATE FUNCTION pgbully.log_get_entry(index bigint)
    RETURNS text
    AS 'MODULE_PATHNAME', 'pgbully_log_get_entry'
    LANGUAGE C STRICT;

CREATE FUNCTION pgbully.log_get_stats()
    RETURNS TABLE(log_size bigint, last_index bigint, commit_index bigint,
                  last_applied bigint, replicated bigint, committed bigint,
                  applied bigint, errors bigint)
    AS 'MODULE_PATHNAME', 'pgbully_log_get_stats'
    LANGUAGE C;

CREATE FUNCTION pgbully.log_get_replication_status()
    RETURNS TABLE(log_size bigint, last_index bigint, commit_index bigint,
                  last_applied bigint, replicated bigint, committed bigint,
                  applied bigint, errors bigint)
    AS 'MODULE_PATHNAME', 'pgbully_log_get_stats'
    LANGUAGE C;

CREATE FUNCTION pgbully.log_sync_with_leader()
    RETURNS boolean
    AS 'MODULE_PATHNAME', 'pgbully_log_sync_with_leader'
    LANGUAGE C;

CREATE FUNCTION pgbully.get_applied_index()
    RETURNS bigint
    AS 'MODULE_PATHNAME', 'pgbully_get_applied_index'
    LANGUAGE C;

CREATE FUNCTION pgbully.record_applied_index(index bigint)
    RETURNS void
    AS 'MODULE_PATHNAME', 'pgbully_record_applied_index'
    LANGUAGE C STRICT;

-- Status views over the log, the command ring and the apply path.
CREATE VIEW pgbully.log_status AS
SELECT pgbully.node_id() AS node_id, s.*
FROM pgbully.log_get_stats() s;

-- The interface's eight columns; get_command_status() carries more.
CREATE VIEW pgbully.command_status AS
SELECT command_id, command_type, status, queued, node_id, key, client_id,
       error_message
FROM pgbully.get_command_status();

CREATE VIEW pgbully.apply_queue_status AS
SELECT * FROM pgbully.get_apply_queue_stats();

-- ---------------------------------------------------------------------------
-- Table and view privileges.  Function privileges are set in one place, at
-- the end of this script.
-- ---------------------------------------------------------------------------

GRANT SELECT ON pgbully.kv TO PUBLIC;
GRANT SELECT ON pgbully.kv_state TO PUBLIC;
GRANT SELECT ON pgbully.kv_pending TO PUBLIC;
GRANT SELECT ON pgbully.kv_store_status TO PUBLIC;
GRANT SELECT ON pgbully.kv_status TO PUBLIC;
GRANT SELECT ON pgbully.endpoint_hashkv TO PUBLIC;
GRANT SELECT ON pgbully.snapshot_status TO PUBLIC;
GRANT SELECT ON pgbully.watch_status TO PUBLIC;
GRANT SELECT ON pgbully.log TO PUBLIC;
GRANT SELECT ON pgbully.log_status TO PUBLIC;
GRANT SELECT ON pgbully.command_status TO PUBLIC;
GRANT SELECT ON pgbully.apply_queue_status TO PUBLIC;
GRANT SELECT ON pgbully.log_state TO PUBLIC;




GRANT SELECT ON pgbully.member_list TO PUBLIC;
GRANT SELECT ON pgbully.member_list_legacy TO PUBLIC;
GRANT SELECT ON pgbully.endpoint_status TO PUBLIC;
GRANT SELECT ON pgbully.endpoint_health TO PUBLIC;
GRANT SELECT ON pgbully.cluster_health TO PUBLIC;
GRANT SELECT ON pgbully.cluster_info TO PUBLIC;
GRANT SELECT ON pgbully.member_details TO PUBLIC;
GRANT SELECT ON pgbully.auth_status TO PUBLIC;
GRANT SELECT ON pgbully.alarm_list TO PUBLIC;

GRANT SELECT ON pgbully.cluster_state TO PUBLIC;
GRANT SELECT ON pgbully.worker_status TO PUBLIC;
GRANT SELECT ON pgbully.cluster_overview TO PUBLIC;
GRANT SELECT ON pgbully.nodes TO PUBLIC;

-- ===========================================================================
-- Function privileges
--
-- Keep this block at the end of the script, and add every new function to
-- it.  PostgreSQL grants EXECUTE to PUBLIC on every new function, so revoke
-- all of them, then grant back exactly the read-only ones.  Writes,
-- membership changes, node control and the rpc_* handlers stay with
-- superusers and with whatever role an administrator grants them to.
-- ===========================================================================
REVOKE ALL ON ALL FUNCTIONS IN SCHEMA pgbully FROM PUBLIC;

-- Membership propagation handlers: never granted.
REVOKE ALL ON FUNCTION pgbully.rpc_membership_apply(bigint, bigint, bigint,
                                                    integer[], text[],
                                                    integer) FROM PUBLIC;
REVOKE ALL ON FUNCTION pgbully.rpc_membership() FROM PUBLIC;

GRANT EXECUTE ON FUNCTION pgbully.node_id() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.leader() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.is_leader() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.term() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.state() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.status() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.peers() TO PUBLIC;

GRANT EXECUTE ON FUNCTION pgbully.get_cluster_status() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_nodes() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_nodes_from_raft() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_nodes_json() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_worker_state() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_version() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_leader() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_term() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_queue_status() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_command_status() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_apply_queue_stats() TO PUBLIC;

GRANT EXECUTE ON FUNCTION pgbully.kv_get(text) TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.kv_exists(text) TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.kv_list_keys() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.kv_get_stats() TO PUBLIC;

GRANT EXECUTE ON FUNCTION pgbully.log_get_entry(bigint) TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.log_get_stats() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.log_get_replication_status() TO PUBLIC;
GRANT EXECUTE ON FUNCTION pgbully.get_applied_index() TO PUBLIC;
