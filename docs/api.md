# SQL API reference

This page covers pgBully's native surface, which lives in the `pgbully`
schema. Functions fall into two groups: **monitoring/control** (for operators
and applications) and **RPC handlers** (called by peer nodes; you normally
never invoke these directly).

pgBully also implements the vendor-neutral cluster-manager interface —
`pgbully.get_cluster_status()`, `pgbully.member_list` and the rest. That is
documented separately in [cluster-api.md](cluster-api.md).

Every function raises an error if the extension is not active (not present in
`shared_preload_libraries`):

```
ERROR:  pgbully is not active
HINT:   Add "pgbully" to shared_preload_libraries and restart the server.
```

---

## Monitoring & control

### `pgbully.node_id() → integer`

This node's configured id, or `NULL` if `pgbully.node_id` is unset. `STABLE`.

```sql
SELECT pgbully.node_id();   -- e.g. 3
```

### `pgbully.leader() → integer`

The id of the node currently believed to be leader, or `NULL` if none is known
yet (e.g. during the first election). `STABLE`.

```sql
SELECT pgbully.leader();    -- e.g. 3
```

### `pgbully.is_leader() → boolean`

`true` if *this* node is the current leader. The canonical guard for
"should I do the leader-only work?". `STABLE`.

```sql
SELECT pgbully.is_leader();
```

```sql
-- Run a singleton job only on the leader:
DO $$
BEGIN
  IF pgbully.is_leader() THEN
    PERFORM run_scheduled_maintenance();
  END IF;
END $$;
```

### `pgbully.state() → text`

This node's role: `follower`, `candidate`, `waiting`, or `leader`. `STABLE`.

### `pgbully.term() → bigint`

The current election term/epoch. Increases by one each time a node assumes
leadership. `STABLE`.

### `pgbully.status() → record`

A single-row summary of this node. `STABLE`. Columns:

| Column | Type | Meaning |
|---|---|---|
| `node_id` | `integer` | this node's id |
| `state` | `text` | `follower` / `candidate` / `waiting` / `leader` |
| `is_leader` | `boolean` | whether this node leads |
| `leader_id` | `integer` | current leader (`NULL` if none) |
| `term` | `bigint` | current term |
| `heartbeat_age_ms` | `bigint` | ms since the last heartbeat from the leader |
| `num_nodes` | `integer` | configured cluster size |
| `elections_started` | `bigint` | elections this node initiated |
| `elections_won` | `bigint` | elections this node won |
| `heartbeats_recv` | `bigint` | heartbeats received |
| `coordinators_recv` | `bigint` | coordinator announcements received |

```sql
SELECT * FROM pgbully.status();
```

### `pgbully.peers() → setof record`

One row per configured node, with live reachability. `STABLE`. Columns:

| Column | Type | Meaning |
|---|---|---|
| `node_id` | `integer` | the peer's id |
| `conninfo` | `text` | its libpq connection string |
| `is_self` | `boolean` | is this the local node? |
| `is_leader` | `boolean` | is this the current leader? |
| `reachable` | `boolean` | was the peer alive at the last exchange? |
| `last_seen` | `timestamptz` | time of the last exchange |

An exchange is either direction: a probe this node sent that the peer
answered, or a message the peer sent us. That matters for a follower, which
never probes anyone — it learns the leader is alive from the heartbeats it
receives.

### `pgbully.cluster` (view)

A convenience view over `pgbully.peers()`, ordered by `node_id`:

```sql
SELECT * FROM pgbully.cluster;
```

```
 node_id │ is_self │ is_leader │ reachable │          last_seen          │     conninfo
─────────┼─────────┼───────────┼───────────┼─────────────────────────────┼──────────────────
       1 │ t       │ f         │ t         │ 2026-06-03 22:38:05.79+05    │ host=db1 port=5432
       2 │ f       │ t         │ t         │ 2026-06-03 22:38:03.20+05    │ host=db2 port=5432
       3 │ f       │ f         │ f         │ 2026-06-03 22:37:41.58+05    │ host=db3 port=5432
```

### `pgbully.force_election() → void`

Asks the local worker to start an election immediately, regardless of timers.
Useful for testing or to hasten convergence after a configuration change.
Restricted to superusers by default.

```sql
SELECT pgbully.force_election();
```

---

## RPC handlers (peer-to-peer)

These are invoked by other nodes' workers over libpq. They are documented for
completeness and debugging; **applications and operators should not call them
directly**. They are revoked from `PUBLIC` on install.

| Function | Signature | Returns | Purpose |
|---|---|---|---|
| `pgbully.rpc_ping` | `()` | `integer` | liveness probe → this node's id |
| `pgbully.rpc_election` | `(from_id integer)` | `integer` | a lower node is electing; triggers our own election |
| `pgbully.rpc_coordinator` | `(leader_id integer, term bigint)` | `bigint` | leader announcement → our (possibly updated) term |
| `pgbully.rpc_heartbeat` | `(leader_id integer, term bigint, kv_version bigint, log_index bigint, member_term bigint, member_version bigint)` | `bigint` | leader heartbeat → our (possibly updated) term |
| `pgbully.rpc_kv_apply` | `(key text, value text, deleted boolean, version bigint, term bigint)` | `bigint` | one replicated key/value row → our store version |
| `pgbully.rpc_kv_stage` | `(key text, value text, deleted boolean, version bigint, term bigint)` | `bigint` | hold an uncommitted write, invisible, until the leader commits or discards it → our term, or `NULL` if the row predates a reset here |
| `pgbully.rpc_kv_discard` | `(key text, version bigint)` | `boolean` | the leader rolled back a held write → whether it was here |
| `pgbully.rpc_kv_since` | `(from_version bigint)` | `setof record` | rows applied after `from_version`, for a peer catching up; a `kv_reset()` made since then comes first, as a row with an empty key |
| `pgbully.rpc_log_apply` | `(log_index bigint, term bigint, data text, commit_index bigint, leader_term bigint)` | `bigint` | one log entry → our last index, or `NULL` if refused as coming from an older term |
| `pgbully.rpc_log_since` | `(from_index bigint)` | `setof record` | entries after `from_index`, for a peer catching up or a new leader filling its log |
| `pgbully.rpc_membership_apply` | `(sender_term bigint, member_term bigint, member_version bigint, node_ids integer[], conninfos text[])` | `boolean` | a membership list from the leader → whether we now hold exactly that list |
| `pgbully.rpc_membership` | `()` | `setof record` | our membership as `(member_term, member_version, node_id, conninfo)`, for a peer catching up |

The `bigint` returned by `rpc_coordinator` / `rpc_heartbeat` is the receiver's
current term, which lets a leader detect that it has been superseded and step
down.

`rpc_heartbeat` also carries the leader's key/value version and last log
index (a peer whose catalog has only the three-argument form gets that form). A follower that
is behind pulls what it missed with `rpc_kv_since`; a follower that is *ahead*
— because it led while this leader was down — pushes what the leader is
missing with `rpc_kv_apply`. See
[cluster-api.md](cluster-api.md#the-keyvalue-store).

It carries the term and version of the leader's membership list as well, by
name (`member_term => …, member_version => …`). A follower holding an older
list pulls the leader's with `rpc_membership`; one holding a newer list
offers it to the leader with `rpc_membership_apply`. A member ignores a
heartbeat from a node that is not in its list unless that node advertises a
newer list, and ignores a coordinator message from a non-member outright, so
a node removed while it was down cannot take over when it returns. See
[cluster-api.md](cluster-api.md#pgbullyadd_nodenode_id-integer-address-text-port-integer--boolean).

---

## Permissions

`EXECUTE` is revoked from `PUBLIC` on every function, then granted back on the
read-only ones only: `node_id`, `leader`, `is_leader`, `state`, `term`,
`status`, `peers`, and the read-only functions of the
[cluster-manager API](cluster-api.md#permissions). Everything else is
superuser-only until granted: the `rpc_*` handlers, `force_election`, and the
writers. The views remain selectable by all roles, given `USAGE` on the
`pgbully` schema. Grant the RPC functions to the dedicated role your peers connect as if
that role is not a superuser:

```sql
GRANT EXECUTE ON FUNCTION pgbully.rpc_ping()                       TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_election(integer)            TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_coordinator(integer, bigint) TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_heartbeat(integer, bigint, bigint, bigint, bigint, bigint) TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_kv_apply(text, text, boolean, bigint, bigint) TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_kv_stage(text, text, boolean, bigint, bigint) TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_kv_discard(text, bigint)     TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_kv_since(bigint)             TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_log_apply(bigint, bigint, text, bigint, bigint) TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_log_since(bigint)            TO repl;
GRANT SELECT, INSERT, UPDATE ON pgbully.log TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_membership_apply(bigint, bigint, bigint, integer[], text[]) TO repl;
GRANT EXECUTE ON FUNCTION pgbully.rpc_membership()                 TO repl;
```
