# SQL functions

This page is the reference for pgBully's native SQL surface, in the
`pgbully` schema: the monitoring and control functions, the `pgbully.cluster`
view, the `rpc_*` handlers that peers call, and the permissions on all of
pgBully's objects. The vendor-neutral interface, including the key/value
store and the replicated log, is in the
[cluster-manager API](cluster-api.md).

Every function raises an error if the library is not loaded through
`shared_preload_libraries`:

```text
ERROR:  pgbully is not active
HINT:  Add "pgbully" to shared_preload_libraries and restart the server.
```

The functions read live state from shared memory, so they are declared
volatile: call them again for a fresh answer.

## Monitoring and control

### `pgbully.node_id() → integer`

This node's id, or `NULL` if none is configured (neither `pgbully.node_id`
nor `pgbully.name` identifies the node).

### `pgbully.leader() → integer`

The id of the node this node believes leads, or `NULL` if none is known, for
example during the first election or after the leader went silent. Compare
`pgbully.get_leader()`, which returns `0` instead.

### `pgbully.is_leader() → boolean`

`true` if this node is the leader. The guard for leader-only work; see
[using leadership in an application](cluster-operations.md#using-leadership-in-an-application).

### `pgbully.state() → text`

This node's worker state: `follower`, `candidate`, `waiting` or `leader`.
The states are described in
[the Bully algorithm](../concepts/bully-algorithm.md#worker-states).

### `pgbully.term() → bigint`

The current term. It grows by one each time a node becomes leader and never
goes back, even across restarts.

### `pgbully.status() → record`

One row summarizing this node:

| Column | Type | Meaning |
|---|---|---|
| `node_id` | `integer` | this node's id (`NULL` if none) |
| `state` | `text` | `follower`, `candidate`, `waiting` or `leader` |
| `is_leader` | `boolean` | whether this node leads |
| `leader_id` | `integer` | the current leader (`NULL` if none is known) |
| `term` | `bigint` | the current term |
| `heartbeat_age_ms` | `bigint` | milliseconds since the leader was last heard from; meaningful on a follower |
| `num_nodes` | `integer` | members in the membership this node holds |
| `elections_started` | `bigint` | elections this node started since PostgreSQL started |
| `elections_won` | `bigint` | elections this node won |
| `heartbeats_recv` | `bigint` | heartbeats received |
| `coordinators_recv` | `bigint` | leader announcements received and accepted |

```sql
SELECT * FROM pgbully.status();
```

The counters live in shared memory and start from zero when PostgreSQL
restarts.

### `pgbully.peers() → setof record`

One row per member, with reachability as this node last saw it:

| Column | Type | Meaning |
|---|---|---|
| `node_id` | `integer` | the member's id |
| `conninfo` | `text` | its connection string |
| `is_self` | `boolean` | whether it is this node |
| `is_leader` | `boolean` | whether it is the current leader |
| `reachable` | `boolean` | whether the last exchange with it succeeded |
| `last_seen` | `timestamptz` | when it was last heard from |

An exchange is either direction: a call this node made that the member
answered, or a message the member sent to this node. The leader calls every
member on every heartbeat, so its view is current. A follower calls only
higher-id members, and only during an election, and hears only from the
leader and from lower-id members starting elections, so its view of the
other followers can be stale. Read reachability on the leader; see
[monitoring](../operations/monitoring.md).

### `pgbully.cluster` (view)

`pgbully.peers()` ordered by `node_id`, with columns `node_id`, `is_self`,
`is_leader`, `reachable`, `last_seen` and `conninfo`.

```sql
SELECT * FROM pgbully.cluster;
```

```text
 node_id | is_self | is_leader | reachable |           last_seen           |      conninfo
---------+---------+-----------+-----------+-------------------------------+--------------------
       1 | t       | f         | t         | 2026-06-03 22:38:05.79+00     | host=db1 port=5432
       2 | f       | t         | t         | 2026-06-03 22:38:03.20+00     | host=db2 port=5432
       3 | f       | f         | f         | 2026-06-03 22:37:41.58+00     | host=db3 port=5432
```

### `pgbully.force_election() → void`

Asks the local worker to run an election now, whatever its timers say. See
[forcing an election](cluster-operations.md#forcing-an-election).
Superuser-only unless granted.

## RPC handlers

Peers deliver every message as a call to one of these functions over libpq.
They are listed for completeness, for granting to the role peers connect as,
and for debugging; applications should not call them. None is executable by
`PUBLIC`.

| Function | Arguments | Returns | Purpose |
|---|---|---|---|
| `pgbully.rpc_ping` | `()` | `integer` | liveness probe; this node's id |
| `pgbully.rpc_election` | `(from_id integer)` | `integer` | a lower node is holding an election; this node's id, which tells it to defer, or `NULL` if this node is not taking part |
| `pgbully.rpc_coordinator` | `(leader_id integer, term bigint, member_term bigint DEFAULT 0, member_version bigint DEFAULT 0)` | `bigint` | a leader announces itself, with its membership version; this node's term afterwards, or a term above the sender's if the sender is not a member and this node's membership is newer than the sender's |
| `pgbully.rpc_heartbeat` | `(leader_id integer, term bigint, kv_version bigint DEFAULT 0, log_index bigint DEFAULT 0, member_term bigint DEFAULT 0, member_version bigint DEFAULT 0)` | `bigint` | the leader's heartbeat, carrying its key/value version, last log index and membership version; this node's term afterwards, or a term above the sender's if the sender is not a member and this node's membership is newer than the sender's |
| `pgbully.rpc_kv_stage` | `(key text, value text, deleted boolean, version bigint, term bigint, sender_id integer DEFAULT 0)` | `bigint` | hold an uncommitted key/value write, invisible, until the leader commits or discards it; this node's term, or `NULL` if the row predates a reset here or the sender is not a member |
| `pgbully.rpc_kv_discard` | `(key text, version bigint, sender_id integer DEFAULT 0)` | `boolean` | the leader rolled back a held write; whether it was held here (`false` if the sender is not a member) |
| `pgbully.rpc_kv_apply` | `(key text, value text, deleted boolean, version bigint, term bigint, sender_id integer DEFAULT 0)` | `bigint` | apply one committed key/value row, unless its term is older than ours or the sender is not a member; this node's store version |
| `pgbully.rpc_kv_since` | `(from_version bigint)` | `setof (key text, value text, deleted boolean, version bigint, term bigint)` | rows applied after `from_version`, with the term each was written in, for a peer catching up or a leader reconciling; a reset made since then comes first, as a deleted row with an empty key, and the version at which this node as leader last changed its store reconciling comes as a row with an empty key that is not deleted |
| `pgbully.rpc_kv_reconcile` | `(history_term bigint, version bigint, sender_id integer DEFAULT 0)` | `bigint` | on the leader, merge the members' stores into its own once per term, or again if the caller's history is later than the leader's; the leader's term, or `NULL` if this node does not lead or the sender is not a member |
| `pgbully.rpc_log_apply` | `(log_index bigint, term bigint, data text, commit_index bigint, leader_term bigint, sender_id integer DEFAULT 0, prev_term bigint DEFAULT -1)` | `bigint` | store one log entry and learn the leader's commit index; this node's last index, or `NULL` if refused as coming from an older term or from a sender that is not a member, or because this node does not hold the entry before it at `prev_term` or would give up a committed entry for it (`-1` skips that check) |
| `pgbully.rpc_log_since` | `(from_index bigint)` | `setof (log_index bigint, term bigint, data text, committed boolean)` | entries after `from_index`, for a peer catching up or a new leader filling its log |
| `pgbully.rpc_membership_apply` | `(sender_term bigint, member_term bigint, member_version bigint, node_ids integer[], conninfos text[], sender_id integer DEFAULT 0)` | `boolean` | install a membership list from the leader; whether this node now holds exactly that list (`false` if the sender is neither a member nor named in a newer list it sends) |
| `pgbully.rpc_membership` | `()` | `setof (member_term bigint, member_version bigint, node_id integer, conninfo text)` | this node's membership, for a peer catching up |

`sender_id` is the calling node's id. A node always passes it, by name; it
falls back to leaving it out when the peer's catalog predates the argument,
and `0`, the default, lets such an older caller through unchecked.

The term returned by `rpc_coordinator()` and `rpc_heartbeat()` is how a
leader learns that a newer leader exists, or that it has been removed, and
steps down. The leader sends a
peer whose catalog has only the three-argument `rpc_heartbeat()` that form,
and the membership arguments by name. What the handlers do with the versions
they carry is explained in [replication](../concepts/replication.md) and in
[architecture](../concepts/architecture.md#rpc-handlers).

## Permissions

`CREATE EXTENSION` revokes `EXECUTE` on every pgBully function from `PUBLIC`,
then grants it back on the read-only ones:

| Group | Functions executable by every role |
|---|---|
| Native | `node_id`, `leader`, `is_leader`, `state`, `term`, `status`, `peers` |
| Cluster state | `get_cluster_status`, `get_nodes`, `get_nodes_from_raft`, `get_nodes_json`, `get_worker_state`, `get_version`, `get_leader`, `get_term`, `get_queue_status`, `get_command_status`, `get_apply_queue_stats` |
| Key/value reads | `kv_get`, `kv_exists`, `kv_list_keys`, `kv_get_stats` |
| Log reads | `log_get_entry`, `log_get_stats`, `log_get_replication_status`, `get_applied_index` |

Everything else is superuser-only until granted: the `rpc_*` handlers,
`force_election`, `init`, `add_node`, `remove_node`, `set_debug`, `test`,
the key/value writers (`kv_put`, `kv_delete`, `kv_compact`, `kv_reset`,
`kv_sync`, `kv_put_local`, `kv_delete_local`), and the log writers
(`replicate_entry`, `log_append`, `log_commit`, `log_apply`,
`log_sync_with_leader`, `record_applied_index`).

Every view, and the tables `pgbully.kv`, `pgbully.kv_state`,
`pgbully.kv_pending`, `pgbully.log` and `pgbully.log_state`, are readable by
every role. The extension does not grant `USAGE` on the `pgbully` schema, so
a role other than the owner needs it before it can use any of these:

```sql
GRANT USAGE ON SCHEMA pgbully TO app;
```

A key/value or log read on a follower that has fallen behind normally pulls
the missing rows from the leader first. That writes to the tables, so for a
role without write access to them, or in a read-only transaction, the read
answers from the local copy instead, which may be stale.

### The role peers connect as

The background worker, and a backend catching up, connect to the other
members as the `user` in each member's connection string. If that role is
not a superuser, grant it the handlers and the tables they write, on every
node:

```sql
GRANT USAGE ON SCHEMA pgbully TO repl;

GRANT EXECUTE ON FUNCTION
    pgbully.rpc_ping(),
    pgbully.rpc_election(integer),
    pgbully.rpc_coordinator(integer, bigint, bigint, bigint),
    pgbully.rpc_heartbeat(integer, bigint, bigint, bigint, bigint, bigint),
    pgbully.rpc_kv_stage(text, text, boolean, bigint, bigint, integer),
    pgbully.rpc_kv_discard(text, bigint, integer),
    pgbully.rpc_kv_apply(text, text, boolean, bigint, bigint, integer),
    pgbully.rpc_kv_since(bigint),
    pgbully.rpc_kv_reconcile(bigint, bigint, integer),
    pgbully.rpc_log_apply(bigint, bigint, text, bigint, bigint, integer, bigint),
    pgbully.rpc_log_since(bigint),
    pgbully.rpc_membership_apply(bigint, bigint, bigint, integer[], text[], integer),
    pgbully.rpc_membership()
TO repl;

GRANT SELECT, INSERT, UPDATE, DELETE
    ON pgbully.kv, pgbully.kv_state, pgbully.kv_pending, pgbully.log
TO repl;
```

[Best practices](../operations/best-practices.md#a-role-for-peer-traffic)
covers creating the role and its `pg_hba.conf` entry. A control plane that
connects as a non-superuser needs the functions it calls granted in the same
way, for example:

```sql
GRANT EXECUTE ON FUNCTION pgbully.add_node(integer, text, integer) TO ctrl;
GRANT EXECUTE ON FUNCTION pgbully.remove_node(integer)             TO ctrl;
```

## NULL arguments

Every pgBully function that takes arguments is declared `STRICT`, so a `NULL`
argument makes it return `NULL` without doing anything, except these:
`pgbully.kv_put(key, NULL)` stores a `NULL` value; `pgbully.kv_delete(NULL)`
returns `false`; and the handlers `rpc_heartbeat`, `rpc_kv_apply` and
`rpc_kv_stage`, which take `NULL` values from peers.
