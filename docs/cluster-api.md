# Cluster-manager API

pgBully's native functions live in the `pgbully` schema and are shaped around
the Bully algorithm — see [api.md](api.md). Alongside them, pgBully implements
the vendor-neutral interface that cluster managers and control planes expect
from any PostgreSQL consensus backend, so an application that only needs to
know who leads runs on pgBully without changes.

That interface also covers a replicated key/value store, and pgBully provides
one — with weaker guarantees than a quorum system can offer, spelled out in
[the key/value store](#the-keyvalue-store) below. It does not provide the
log-replication functions: without a quorum there is nothing meaningful to put
behind them.

Everything lives in the `pgbully` schema — functions, views and tables alike.
The schema *is* the namespace, so nothing carries a redundant `pgbully_`
prefix: it is `pgbully.get_cluster_status()`, never
`pgbully.pgbully_get_cluster_status()`.

---

## Cluster lifecycle

### `pgbully.init() → boolean`

Loads the membership into shared memory and wakes the election worker: the
list saved in `pgbully.members` if the membership has ever been changed at
runtime, otherwise `pgbully.nodes`.
Returns `false` with a warning — rather than raising — if the extension is not
in `shared_preload_libraries` or neither `pgbully.node_id` nor `pgbully.name`
identifies the node.

Calling it is optional: the worker loads the membership itself at startup and
on every `SIGHUP`.

### `pgbully.add_node(node_id integer, address text, port integer) → boolean`

Adds a member, or re-points an existing one. **Run it on the leader**: on a
follower it raises, naming the leader, exactly like a key/value write. The
address and port are turned into a libpq conninfo, carrying over the `dbname`
and `user` already in use by the cluster:

```sql
SELECT pgbully.add_node(4, '10.0.0.4', 5432);
-- conninfo becomes: host='10.0.0.4' port=5432 dbname='app' user='repl'
```

The leader numbers the new list with its term and the next membership
version, saves it, and pushes it to every member. It returns `true` once a
majority of the new list — the leader included — holds it. Short of a
majority it returns `false` with a `WARNING`, and
`pgbully.get_command_status()` lists the change as `proposed`: it is in effect
on the leader and on the members that received it, and the rest pick it up
from the leader's heartbeats when they are reachable again.

If the new member outranks the leader, an election follows so it can take
over. A new node started with `pgbully.initial_cluster_state = 'existing'`
waits passively for exactly this call; see
[configuration.md](configuration.md#pgbullyinitial_cluster_state).

Membership is persistent and leader-owned:

- **Saved.** Every node writes the list it holds to `pgbully.members` in the
  data directory, and reads it back on startup. `pgbully.nodes` only seeds the
  list a node starts with; once the membership has been changed at runtime,
  editing `pgbully.nodes` and reloading no longer changes it.
- **Caught up.** The leader advertises the term and version of its list on
  every heartbeat. A member that was down while the list changed pulls the
  current one when it is back; a member holding a *newer* list — because the
  leader itself was down — hands it to the leader.
- **Agreed.** Once caught up, `pgbully.get_nodes()` and
  `pgbully.get_nodes_from_raft()` list the same members on every node.

Raises on a non-positive id, an empty address, a port outside 1–65535, or a
cluster already holding the maximum of 64 nodes.

### `pgbully.remove_node(node_id integer) → boolean`

Drops a member. Leader only, propagated and confirmed like
`pgbully.add_node()`. The node removed is sent the new list as well, so it
learns that it is out: its worker goes idle and it stops taking part. Returns
`false` with a warning if the node was not a member; raises if you try to
remove the leader itself.

A member ignores election messages from a node that is not in its list, so a
node removed while it was down cannot take the cluster over when it comes
back. It still believes in its old list, though, and may report itself as
leader of it; set `pgbully.enabled = off` on it, or delete its
`pgbully.members`, before bringing it back.

---

## Introspection

### `pgbully.get_cluster_status() → table`

One row describing this node's view of the cluster.

| Column | Type | Notes |
|---|---|---|
| `node_id` | `integer` | This node's id |
| `current_term` | `bigint` | Current term/epoch |
| `leader_id` | `bigint` | Current leader; `0` when none is known |
| `state` | `text` | `leader`, `follower` or `candidate` |
| `num_nodes` | `integer` | Configured members |
| `messages_processed` | `bigint` | Bully messages handled, both directions |
| `heartbeats_sent` | `bigint` | Heartbeats this node has sent as leader |
| `elections_triggered` | `bigint` | Elections this node has started |

`state` reports only the three standard names. pgBully's internal `waiting`
state — ELECTION sent to higher-id peers, no winner announced yet — is an
election in progress and reports as `candidate`. Use `pgbully.state()` when
you want the exact internal state.

### `pgbully.get_nodes() → table`

One row per configured member.

| Column | Type | Notes |
|---|---|---|
| `node_id` | `integer` | Member id |
| `address` | `text` | Host from the member's conninfo |
| `port` | `integer` | Port from the member's conninfo |
| `is_leader` | `boolean` | Is this member the current leader? |

`address` and `port` are recovered from each member's conninfo through libpq,
so an entry that omits the port still reports the port the worker actually
dials. `hostaddr` is used when no `host` is given. If a conninfo cannot be
parsed at all, `address` reports it verbatim and `port` is `0`.

### `pgbully.get_nodes_json() → text`

The membership as a JSON array:

```json
[{"id":1,"address":"10.0.0.1:5432","port":5432,"active":true},
 {"id":2,"address":"10.0.0.2:5432","port":5432,"active":false}]
```

`active` is reachability as last observed by the worker; the local node is
always active. This is what the etcd-style views below read.

`pgbully.get_nodes_from_raft()` is the same function under the name the
interface specifies, and is kept so that code written against the interface
works unmodified.

### `pgbully.is_leader() → boolean`

Whether this node currently holds leadership. Same as `pgbully.is_leader()`.

### `pgbully.get_leader() → bigint`

The current leader's id, or **`0`** when none is known. Note the difference
from `pgbully.leader()`, which returns `NULL` in that case.

### `pgbully.get_term() → bigint`

The current term. Same as `pgbully.term()`.

### `pgbully.get_worker_state() → text`

`RUNNING` when the election worker is up and `pgbully.enabled` is on,
`STOPPED` otherwise.

### `pgbully.get_version() → text`

`pgbully-<version>`, for example `pgbully-1.0`.

### `pgbully.test() → boolean`

A self-check: shared memory is attached, `pgbully.node_id` is set, and that id
appears in `pgbully.nodes`. Emits a warning explaining which check failed.

### `pgbully.set_debug(enabled boolean) → boolean`

Turns per-iteration state logging in the worker on or off, cluster-wide within
this instance. Returns the setting now in effect. Output looks like:

```
LOG:  pgbully: state=follower term=7 leader=3 heartbeat_age=214ms election=no
```

### `pgbully.get_queue_status() → table`

Always empty. The interface allows a backend to queue configuration commands
for an asynchronous applier; pgBully applies membership changes synchronously.
Columns are `cmd_position`, `command_type`, `node_id`, `address`, `port`,
`log_data`.

### `pgbully.get_command_status() → table`

The most recent 128 commands on this node — key/value writes
(`kv_put`, `kv_delete`, `kv_compact`, `kv_reset`), log operations
(`log_append`, `log_commit`, `log_apply`) and membership changes
(`add_node`, `remove_node`) — oldest first. Use it to find out what became of
a write whose result you did not see.

| Column | Type | Notes |
|---|---|---|
| `command_id` | `bigint` | Increases with every command on this node |
| `command_type` | `text` | `kv_put`, `kv_delete`, `kv_compact`, `kv_reset`, `log_append`, `log_commit`, `log_apply`, `add_node`, `remove_node` |
| `status` | `text` | `pending`, `proposed` (sent to the peers, outcome not confirmed), `applied` or `failed` |
| `queued` | `boolean` | True while the command is still `pending` |
| `node_id` | `integer` | The member added or removed; `NULL` for key/value commands |
| `key` | `text` | The key written; `NULL` for other commands |
| `client_id` | `text` | `<backend pid>.<sequence>`, unique per call |
| `error_message` | `text` | Why a `failed` command failed, or why a `proposed` key/value write is not yet `applied` |
| `version` | `bigint` | The version a key/value write took; `NULL` for other commands |
| `acked` | `integer` | Nodes holding the write, the leader included: at first those that held it before `kv_put()`/`kv_delete()` returned, after the commit those it was applied on |
| `needed` | `integer` | Nodes that make a majority of the configured membership |

A key/value write goes through these states:

| When | `status` | `error_message` |
|---|---|---|
| `kv_put()`/`kv_delete()` returned `true` | `proposed` | — |
| returned `NULL` | `proposed` | `not confirmed by a majority within … ms: held on N of M required nodes` |
| returned `false` (rejected) | `failed` | `rejected: a peer is at term …` |
| the transaction committed and the push reached a majority | `applied` | — |
| it committed but the push reached fewer | `proposed` | `committed on the leader and applied on N of M required nodes; …` |
| it rolled back, whole or to a savepoint | `failed` | `the transaction was rolled back` / `rolled back to a savepoint` |

The list lives in shared memory: it is per node, and it starts empty when
PostgreSQL restarts.

### `pgbully.get_apply_queue_stats() → record`

The health of the path that applies rows arriving from the leader. pgBully
applies each row in the call that delivers it, so nothing waits and nothing
is dropped: `queue_depth` and the three `dropped_*` counters are always `0`.
There is no queue to have a capacity and nothing is retried, so
`queue_capacity`, `retry_index` and `retry_attempts` are `NULL`.

| Column | Type | Notes |
|---|---|---|
| `entries_enqueued` / `entries_dequeued` | `bigint` | Rows that arrived from the leader, pushed or pulled during catch-up |
| `entries_rejected` | `bigint` | Rows refused because they carried a stale term |
| `last_applied_index` | `bigint` | The key/value version this node has reached |
| `command_queue_depth` | `integer` | Commands on this node still `pending` |

---

## Views

### etcd-style

| View | Mirrors |
|---|---|
| `pgbully.member_list` | `etcdctl member list` |
| `pgbully.member_list_legacy` | the same, built from `pgbully.get_nodes()` |
| `pgbully.endpoint_status` | `etcdctl endpoint status` |
| `pgbully.endpoint_health` | `etcdctl endpoint health` |
| `pgbully.cluster_health` | `etcdctl cluster-health` |
| `pgbully.cluster_info` | cluster identity and size |
| `pgbully.member_details` | per-member detail |
| `pgbully.alarm_list` | alarm listing (always `NONE`) |
| `pgbully.auth_status` | authentication status |
| `pgbully.kv_status` | key/value summary |
| `pgbully.endpoint_hashkv` | `etcdctl endpoint hashkv`: an MD5 checksum of this node's live keys and values, so two nodes in sync report the same `hash` |
| `pgbully.snapshot_status` | `etcdctl snapshot status`, describing the store as it stands: pgBully keeps no snapshot files |
| `pgbully.watch_status` | watch status; always empty, since pgBully has no watches |

`pgbully.member_list` is the useful one day to day:

```sql
SELECT * FROM pgbully.member_list;

 memberID |    peerURLs     |   clientURLs    |   status
----------+-----------------+-----------------+-------------
 1        | 10.0.0.1:5432   | 10.0.0.1:5432   | follower
 2        | 10.0.0.2:5432   | 10.0.0.2:5432   | unavailable
 3        | 10.0.0.3:5432   | 10.0.0.3:5432   | leader
```

### Cluster state

| View | Contents |
|---|---|
| `pgbully.cluster_state` | Cluster status joined with this node's address and worker state |
| `pgbully.cluster_overview` | The same, trimmed to the columns a dashboard needs |
| `pgbully.worker_status` | `worker_state`, `is_running` |
| `pgbully.nodes` | `pgbully.get_nodes()` plus the current term and state |

### Log, commands and apply path

| View | Reads |
|---|---|
| `pgbully.log_status` | this node's id plus [`pgbully.log_get_stats()`](#pgbullylog_get_stats-and-pgbullylog_get_replication_status) |
| `pgbully.command_status` | [`pgbully.get_command_status()`](#pgbullyget_command_status--table) |
| `pgbully.apply_queue_status` | [`pgbully.get_apply_queue_stats()`](#pgbullyget_apply_queue_stats--record) |
| `pgbully.kv_store_status` | key/value store health: entry counts, operation counters, version |

One name needs a word of warning: **`pgbully.nodes`** is both this view and
the membership setting. They live in different namespaces and never collide in
practice — `SELECT * FROM pgbully.nodes` reads the view, `SHOW pgbully.nodes`
reads the setting — but they are not the same object.

---

## The key/value store

A small replicated store for cluster-scoped configuration — which node is
active, where a job should run — that any node can read locally without a
round trip.

### What it guarantees, and what it does not

pgBully elects a leader. It has no quorum, so the store
cannot offer what a Raft-backed one does. It offers this instead:

| | |
|---|---|
| **Writes** | Accepted **only on the leader**. A write on a follower raises, naming the leader, rather than being forwarded — so you always know which node took your data. |
| **Ordering** | Every write takes the next version from a counter the leader owns and carries the term it was written under. A peer applies a row only if the term is at least its own and the version beats what it holds, so a deposed leader's late writes are dropped on arrival. |
| **Replication** | A write is part of the caller's transaction. Before `kv_put()`/`kv_delete()` return, the row is sent to every peer to *hold*: kept in `pgbully.kv_pending`, invisible to every read, and the call reports whether a majority holds it (see [what a write's result means](#what-a-writes-result-means)). When the transaction commits, the writing backend pushes the row to every reachable peer, before the commit returns, and that push makes it visible; when it rolls back, whole or to a savepoint, the peers are told to drop it, so a rolled-back write never becomes visible anywhere but in the leader's own transaction. An unreachable peer does not fail the write. `PREPARE TRANSACTION` is refused after a key/value write, since nothing would push it at `COMMIT PREPARED`. |
| **Catch-up** | The leader advertises its version on every heartbeat. A follower that is behind pulls what it missed before answering a read. "Behind" is measured from the highest version below which it holds *every* row, not from the highest version it holds, so a push that was lost is pulled even after later pushes arrived; that mark is kept in `pgbully.kv_state` and survives a restart. Conversely, a follower that is *ahead* — because it led while the current leader was down — pushes what the leader is missing. A node that was down heals in both directions. |
| **Reads** | Local, and so may be stale by up to one heartbeat. |

> **This is not a quorum store.** A write is durable on the leader, and
> `kv_put()` can tell you that a majority held it, but no election ever looks
> at who holds what: a network partition can still strand recent writes on
> the side that loses the election. Do not put anything in it that you cannot
> afford to lose.

### What a write's result means

`pgbully.kv_put()` and `pgbully.kv_delete()` wait, up to
`pgbully.kv_write_timeout` (default `5s`), until a majority of the configured
nodes — the leader counts as one — holds the write, and return:

| Result | Meaning |
|---|---|
| `true` | A majority holds the write durably, the leader in its own transaction and each peer as a pending row. It becomes visible on all of them when your transaction commits, and nowhere if it rolls back. |
| `NULL` | No majority confirmed within the timeout. The write is still part of your transaction: if it commits, it is applied on the leader and pushed to the peers like any other, so it may well end up everywhere. Check `pgbully.get_command_status()` to see how far it got. |
| `false` | The write was rejected and nothing was written: a peer is at a newer term, so this node no longer leads (it learns so on the next heartbeat). `kv_delete()` also returns `false` for a key that was not there. |

Majority means more than half of the members in `pgbully.nodes` (or as
changed by `pgbully.add_node()`), whether they are up or not: two of two, two
of three, three of four or five. A single-node cluster is its own majority, so
there `true` costs nothing. With `kv_write_timeout = 0` the call does not wait
for the peers at all and returns `NULL` unless the leader alone is a majority.

Why the peers *hold* the row rather than apply it: the leader commits after
the call returns, when your transaction does, and a write it rolls back must
not appear on a follower. So a peer keeps the row in `pgbully.kv_pending`,
where no read, catch-up or `endpoint_hashkv` sees it, until the leader's
commit pushes it or its rollback discards it. If that message is lost — the
leader crashed, the network dropped it — the peer settles the row the next
time it catches up from the leader (on a read that finds it behind, or
`pgbully.kv_sync()`): a write the leader committed, or overwrote since, is
taken from the leader's table; one the leader does not have is dropped once it
can no longer belong to a transaction still open there — it is older than
`pgbully.kv_write_timeout`, or from an older term. A newer write of the same
key, or a `kv_reset()`, also settles it.

What `true` does **not** promise, under the Bully algorithm:

- **That the write survives the leader.** pgBully elects the highest
  reachable id, not the node with the most writes, and a new leader does not
  promote the rows it holds pending: it cannot know whether the old leader
  committed them. A write the leader committed reaches the others when the old
  leader comes back and they catch up from it, or when it pushes its rows to a
  new leader that is behind (see *Catch-up* above). If the old leader's data
  is lost, so is the write.
- **That the write is visible on a majority yet.** It is visible once your
  transaction commits and the push reaches the peers; until then only your
  transaction sees it. `get_command_status()` shows whether the commit's push
  reached a majority (`applied`) or not (`proposed`).
- **Linearizable reads.** Reads stay local and may be stale by up to a
  heartbeat, majority or not.
- **Protection from split brain.** In a partition each side may elect a
  leader. The side without a majority returns `NULL` (or `false`) for every
  write — the signal that it may be the minority — but a write that returned
  `NULL` still commits locally if the transaction does.

### `pgbully.kv_put(key text, value text) → boolean`

Store a key. Leader only. Returns `true` once a majority of the nodes holds
the write, `NULL` if that is not confirmed within `pgbully.kv_write_timeout`,
and `false` if the write was rejected; see
[what a write's result means](#what-a-writes-result-means).

```sql
SELECT pgbully.kv_put('app/mode', 'active');
```

On a follower:

```
ERROR:  cannot store a key: this node is not the leader
DETAIL: Node 2 currently leads the cluster.
HINT:   Key/value writes must be issued on the leader.
```

A `NULL` value is stored as `NULL`, which is distinct from the key being
absent — use `pgbully.kv_exists()` to tell them apart.

### `pgbully.kv_get(key text) → text`

Read a key from this node, or `NULL` if it is not there. Works on any node,
and catches up from the leader first if this node has fallen behind.

### `pgbully.kv_delete(key text) → boolean`

Delete a key. Leader only. Returns `false` if the key was not there, and
otherwise answers like `kv_put()`: `true`, `NULL` or `false`.

The row becomes a tombstone rather than disappearing, because a row that is
gone cannot be replicated — a follower would otherwise never learn of the
deletion. `pgbully.kv_compact()` clears them.

### `pgbully.kv_exists(key text) → boolean`

Whether the key is present on this node. Catches up first, like `kv_get()`.

### `pgbully.kv_list_keys() → text`

The live keys as a JSON array, in key order:

```sql
SELECT pgbully.kv_list_keys();
 ["app/mode","app/owner"]
```

### `pgbully.kv_get_stats() → table`

| Column | Type | Notes |
|---|---|---|
| `num_entries` | `integer` | Rows in the table, tombstones included |
| `total_operations` | `bigint` | Puts + deletes + gets since this node started |
| `last_applied_index` | `bigint` | The store's version on this node |
| `puts` / `deletes` / `gets` | `bigint` | Per-operation counters since startup |
| `active_entries` | `integer` | Live keys |
| `deleted_entries` | `integer` | Tombstones awaiting compaction |

The counters live in shared memory and reset when PostgreSQL restarts;
`last_applied_index` does not, because it is re-seeded from the table.

### `pgbully.kv_compact() → boolean`

Drop tombstones, which is what keeps a delete-heavy store from growing
forever. Leader only. Only rows below the current version go, so the version
never moves backwards.

A `NOTICE` names the version compacted to: a peer that has not caught up past
it will never learn of those deletions. Compact when the cluster is healthy,
not while a node is down.

### `pgbully.kv_reset() → boolean`

Empty the store on this node and every reachable peer. Leader only,
superuser-only, and exactly as blunt as it sounds.

A reset is the leader declaring a new baseline, so it takes precedence: every
peer adopts the leader's version rather than keeping its own. Without that, a
node holding a higher version would decide the leader was behind and push the
emptied rows straight back.

The reset is durable. Every node records the highest version it has issued or
applied in the one-row table `pgbully.kv_state`, so a node restarted after a
reset picks up its version counter where it left off instead of starting again
from the (now empty) store.

A reset is replicated like a write. It carries a version, and a peer that
missed the push receives it when it next catches up: `rpc_kv_since()` sends
it first, as a row with an empty key, so the peer drops its stale rows before
taking newer ones. Every node remembers the version of the last reset it
applied (`pgbully.kv_state.reset_version`) and refuses any row older than it,
so a peer that has not caught up yet cannot push the dropped rows back.

### `pgbully.kv_put_local(key text, value text) → boolean`

Change this node's copy of a key without involving the leader or any peer —
for repairing one node by hand. Works on any node. The row keeps the version
it had (0 for a new key), so it is not replicated: the next write of the same
key from the leader replaces it, and `pgbully.kv_reset()` clears it. Returns
`true`.

### `pgbully.kv_delete_local(key text) → boolean`

Remove this node's copy of a key outright, without a tombstone and without
involving the leader or any peer. Returns `true` if the key was live on this
node, `false` otherwise.

### `pgbully.kv_sync() → bigint`

Pull from the leader now instead of waiting for the next read, and return the
version this node ends up at. Useful right after a node rejoins, and in tests
that cannot wait a heartbeat.

### The table

The rows live in `pgbully.kv`, which you can read directly:

```sql
SELECT key, value, version, term, updated_at
FROM   pgbully.kv
WHERE  NOT deleted
ORDER  BY key;
```

It is marked as extension configuration, so `pg_dump` includes its contents.
Write to it only through the functions above — a direct `INSERT` is not
replicated and does not move the version counter.

Writes the leader has sent but not committed sit in `pgbully.kv_pending`
(`key`, `value`, `deleted`, `version`, `term`, `held_at`) on each follower
until they are settled. Nothing reads it but the store itself; it is there to
look at, and is not dumped.

---

## The replicated log

An ordered log of text entries, owned by the leader and copied to every
member, for cluster-scoped events that need an agreed order.

| | |
|---|---|
| **Appends** | Accepted **only on the leader**, like key/value writes. Entries are numbered densely from 1 and carry the term they were written in. |
| **Not transactional** | The leader stores each entry in a transaction of its own before it sends it anywhere, so an append takes effect at once and stays even if the calling transaction rolls back, exactly like `nextval()`. That is what keeps the numbering dense and every member's copy identical to the leader's. |
| **Replication** | The appending backend pushes the entry to every reachable member. A member refuses an entry from a sender whose term is older than its own, so a deposed leader cannot write through it; where it already holds a different entry at the same index it keeps the one with the higher term. |
| **Commit** | An entry is committed once a majority of the configured members, the leader included, holds it. The leader then tells the members that took it. |
| **Catch-up** | The leader advertises its last index on every heartbeat. A follower that is behind pulls what it is missing before answering a read, or at once with `log_sync_with_leader()`. A push that was lost is pulled even after later pushes arrived. |
| **New leaders** | Bully elects the highest reachable id, not the member with the longest log, so before its first append in a term a new leader pulls every entry it lacks from the members it can reach. |
| **Applied index** | How far the application has consumed the log. It is this node's own bookkeeping, kept in `pgbully.log_state`, survives restarts, and is part of the caller's transaction. |

> **What "committed" means here.** A committed entry is held by a majority.
> But leadership is decided by id, not by who holds the most entries, so a
> network partition can elect a leader on each side, and an entry that only
> the losing side committed is replaced when the partition heals. Treat the
> log as an ordered event stream that survives the loss of a minority of
> members, not as a consensus log.

### `pgbully.replicate_entry(entry_data text) → boolean`

Append an entry in the current term. Leader only. Returns `true` once a
majority holds it and it is committed, or `NULL` if a majority did not
confirm it: the entry is stored and may still be committed later.

### `pgbully.log_append(term bigint, data text) → boolean`

Append an entry recorded under an explicit term. Leader only. The term may be
older than the current one, but not newer, and not older than the last
entry's. Returns `false`, counted in `errors`, if the term is refused, and
`true` once the entry is stored and sent.

### `pgbully.log_commit(index bigint) → boolean`

Mark every entry up to `index` committed on this node. `false`, counted as an
error, if this node holds no entry at `index`.

### `pgbully.log_apply(index bigint) → boolean`

Record that the application has applied every committed entry up to `index`.
`false`, counted as an error, if the entry is absent or not committed: an
uncommitted entry may still be replaced.

### `pgbully.log_get_entry(index bigint) → text`

The entry at `index`, or `NULL`. Works on any node, and catches up from the
leader first if this node has fallen behind.

### `pgbully.log_get_stats()` and `pgbully.log_get_replication_status()`

One row, the same from both:

| Column | Type | Meaning |
|---|---|---|
| `log_size` | `bigint` | entries held on this node |
| `last_index` | `bigint` | highest index held |
| `commit_index` | `bigint` | highest index held and committed |
| `last_applied` | `bigint` | the recorded applied index |
| `replicated` | `bigint` | entries this node, as leader, got a majority to hold |
| `committed` | `bigint` | entries held and committed |
| `applied` | `bigint` | entries held and applied |
| `errors` | `bigint` | refused appends, commits and applies |

### `pgbully.log_sync_with_leader() → boolean`

Pull from the leader now. `true` if this node then holds every entry the
leader has advertised, or is the leader; `false` if no leader is reachable.

### `pgbully.get_applied_index() → bigint` and `pgbully.record_applied_index(index bigint) → void`

Read the persisted applied index (0 until something is recorded), or set it
outright, marking the committed entries up to it applied.

The entries are in `pgbully.log`, which every role may read. Appends, commit
and apply are superuser-only by default; the reads and the stats are granted
to `PUBLIC`.

---

## Permissions

`EXECUTE` is revoked from `PUBLIC` on every function, then granted back on
the read-only ones: `pgbully.get_cluster_status`, `get_nodes`,
`get_nodes_from_raft`, `get_nodes_json`, `get_worker_state`, `get_version`,
`get_leader`, `get_term`, `get_queue_status`, `is_leader`, `kv_get`,
`kv_exists`, `kv_list_keys` and `kv_get_stats`. Everything else is left to
superusers: the functions that change cluster state (`pgbully.init`,
`pgbully.add_node`, `pgbully.remove_node`), the two that change how the node
behaves or reports (`pgbully.set_debug`, `pgbully.test`), and the key/value
writers, including `kv_sync`, `kv_put_local` and `kv_delete_local`.

A key/value read on a follower that has fallen behind normally pulls the
missing rows from the leader first. That writes to `pgbully.kv`, so in a
read-only transaction, or for a role without write access to the table, the
read answers from the local copy instead, which may be stale.

Grant explicitly if your control plane connects as a non-superuser:

```sql
GRANT EXECUTE ON FUNCTION pgbully.add_node(integer, text, integer) TO ctrl;
GRANT EXECUTE ON FUNCTION pgbully.remove_node(integer)             TO ctrl;
```

---

## NULL arguments

Every function above that takes arguments, except `pgbully.kv_put()` and
`pgbully.kv_delete()`, is declared `STRICT`: pass `NULL` for any argument and
it returns `NULL` without doing anything. `pgbully.kv_put(key, NULL)` stores
a `NULL` value, and `pgbully.kv_delete(NULL)` returns `false`.

---

## Differences from the native API, at a glance

| | Native | Cluster-manager API |
|---|---|---|
| No leader | `pgbully.leader()` → `NULL` | `pgbully.get_leader()` → `0` |
| Internal `waiting` state | `pgbully.state()` → `waiting` | `state` → `candidate` |
| Membership shape | `id:conninfo` | `(node_id, address, port)` |
| Membership changes | `pgbully.nodes` seeds the list | `pgbully.add_node()` / `remove_node()` on the leader, persisted |
