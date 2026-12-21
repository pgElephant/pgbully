# Configuration

pgBully is configured with GUC parameters in `postgresql.conf` or with
`ALTER SYSTEM`. It reserves the `pgbully.` prefix, so a misspelt
`pgbully.*` setting is reported rather than silently ignored.

| Parameter | Type | Default | Context |
|---|---|---|---|
| [`pgbully.node_id`](#pgbullynode_id) | integer | `0` | restart |
| [`pgbully.nodes`](#pgbullynodes) | string | `''` | reload |
| [`pgbully.name`](#pgbullyname) | string | `''` | restart |
| [`pgbully.initial_cluster`](#pgbullyinitial_cluster) | string | `''` | reload |
| [`pgbully.initial_cluster_state`](#pgbullyinitial_cluster_state) | enum | `new` | restart |
| [`pgbully.data_dir`](#pgbullydata_dir) | string | `''` | restart |
| [`pgbully.heartbeat_interval`](#pgbullyheartbeat_interval) | milliseconds | `1s` | reload |
| [`pgbully.election_timeout`](#pgbullyelection_timeout) | milliseconds | `5s` | reload |
| [`pgbully.connect_timeout`](#pgbullyconnect_timeout) | milliseconds | `2s` | reload |
| [`pgbully.kv_write_timeout`](#pgbullykv_write_timeout) | milliseconds | `5s` | any session |
| [`pgbully.enabled`](#pgbullyenabled) | boolean | `on` | reload |
| [`pgbully.log_level`](#pgbullylog_level) | enum | `info` | reload |

## Identity and membership

A node needs to know who it is and who the other members are. Give it either
an id and an id-keyed list (`pgbully.node_id` and `pgbully.nodes`), or a name
and a name-keyed list (`pgbully.name` and `pgbully.initial_cluster`).

### `pgbully.node_id`

- **Type:** integer · **Default:** `0` · **Range:** `0` to `2147483647` ·
  **Context:** postmaster (restart)
- This node's id. It must match exactly one entry in the membership. `0`
  means "take it from `pgbully.name`"; if both are set and disagree,
  `pgbully.node_id` wins and a warning is logged.
- **Higher ids win elections.** Give the highest id to the node you most want
  to lead in normal operation.

### `pgbully.nodes`

- **Type:** string · **Default:** `''` · **Context:** sighup (reload)
- The membership as a comma-separated list of `id: conninfo` entries:

  ```ini
  pgbully.nodes = '1: host=10.0.0.1 port=5432 dbname=postgres user=repl, 2: host=10.0.0.2 port=5432 dbname=postgres user=repl, 3: host=10.0.0.3 port=5432 dbname=postgres user=repl'
  ```

- Each conninfo is a libpq connection string, in `key=value` or
  `postgresql://` URI form. It should name the `dbname` in which
  `CREATE EXTENSION pgbully` was run and enough to authenticate (`user`, and a
  password file or other method as your `pg_hba.conf` requires). Because
  entries are separated by commas, a conninfo cannot itself contain a comma.
- Configure the same list on every node. The entry whose id is this node's
  describes the node itself: elections and heartbeats never use it, but the
  leader stores its own replicated-log entries through it, so it must be
  reachable from the node itself.
- Ids are positive integers; at most 64 entries; each conninfo at most 511
  bytes. A malformed value is rejected when the configuration is loaded.
- `postgresql.conf` does not allow a quoted value to span lines, so write the
  whole list on one line, as above, however long it gets. The same applies to
  `pgbully.initial_cluster`.
- A reload re-reads the list and drops cached peer connections, so a changed
  conninfo takes effect at once, until the membership is first changed at
  runtime; see [membership after startup](#membership-after-startup).

### `pgbully.name`

- **Type:** string · **Default:** `''` · **Context:** postmaster (restart)
- This node's name in `pgbully.initial_cluster`. When `pgbully.node_id` is
  `0`, the node takes the id that name has there. A name cannot contain `=`,
  `:`, `,` or white space.

### `pgbully.initial_cluster`

- **Type:** string · **Default:** `''` · **Context:** sighup (reload)
- The membership as named members, an alternative to `pgbully.nodes`: a
  comma-separated list of `name=conninfo` or `id:name=conninfo` entries.

  ```ini
  pgbully.name            = 'db2'
  pgbully.initial_cluster = 'db1=host=10.0.0.1 port=5432 dbname=postgres, db2=host=10.0.0.2 port=5432 dbname=postgres, db3=host=10.0.0.3 port=5432 dbname=postgres'
  ```

- **How names map to ids.** Without explicit ids, members are numbered `1`,
  `2`, `3`, ... in list order, so every node must list them in the *same
  order*, and a later entry outranks an earlier one (`db3` above leads). With
  `id:name=conninfo` the ids are yours to choose:
  `'10:db1=host=..., 20:db2=host=...'`. Either every entry carries an id or
  none does, and names must be unique. The name is everything before the
  first `=`; the rest of the entry is the conninfo.
- If `pgbully.nodes` is also set, it wins and a warning is logged.
- Like `pgbully.nodes`, this only seeds the membership.

### `pgbully.initial_cluster_state`

- **Type:** enum (`new`, `existing`) · **Default:** `new` ·
  **Context:** postmaster (restart)
- `new`: the node is a member of the cluster its configuration describes and
  takes part in elections at once.
- `existing`: the node is joining a cluster that is already running. If it
  has no saved membership it stays passive: it answers election messages as
  not taking part and never elects itself, even with the highest id, until the
  leader's `pgbully.add_node()` sends it the membership. From then on it is an
  ordinary member and, having saved the list, starts normally after a
  restart. See
  [joining a running cluster](cluster-operations.md#joining-a-running-cluster).

### `pgbully.data_dir`

- **Type:** string · **Default:** `''` · **Context:** postmaster (restart)
- Directory for pgBully's own files, `pgbully.term` (the highest term the
  node has seen) and `pgbully.members` (the saved membership). Empty means
  the PostgreSQL data directory; a relative path is taken from the data
  directory. The directory is created at startup if it does not exist.

## Timing

All four timing parameters take PostgreSQL's time units, so `'250ms'`, `'2s'`
and `'1min'` are accepted, and `SHOW` reports them in the most readable unit.
A value outside the range is rejected when the configuration is loaded.

### `pgbully.heartbeat_interval`

- **Type:** milliseconds · **Default:** `1s` · **Range:** `50ms` to `10min` ·
  **Context:** sighup (reload)
- How often the leader sends a heartbeat to every member. How soon a dead
  leader is noticed is governed by `election_timeout`; a shorter interval
  keeps the followers' timers fresher, which lets a shorter election timeout
  be used safely, at the cost of more traffic.

### `pgbully.election_timeout`

- **Type:** milliseconds · **Default:** `5s` · **Range:** `100ms` to `1h` ·
  **Context:** sighup (reload)
- How long a follower goes without hearing from the leader before it starts
  an election, and how long a node that deferred to a higher id waits for it
  to announce itself before trying again. It must comfortably exceed one
  heartbeat round; see [tuning the timeouts](#tuning-the-timeouts).

### `pgbully.connect_timeout`

- **Type:** milliseconds · **Default:** `2s` · **Range:** `100ms` to `1min` ·
  **Context:** sighup (reload)
- Bounds each call to a peer, in two ways:
    - as the `statement_timeout` of every peer connection, in milliseconds as
      given, so a hung peer cannot hold the caller longer than this;
    - as libpq's `connect_timeout` when a connection is opened. libpq counts
      that in whole seconds and never waits less than 2 seconds, so the value
      is truncated to seconds and **opening a connection to an unreachable
      peer can take 2 seconds even when this is set lower**.
- Connections are cached, so the connect bound matters only when a peer is
  down or the cached connection has failed. A peer whose host actively
  refuses the connection fails at once; one whose packets are dropped costs
  the full connect timeout.

### `pgbully.kv_write_timeout`

- **Type:** milliseconds · **Default:** `5s` · **Range:** `0` to `1h` ·
  **Context:** user (any session may set it)
- How long `pgbully.kv_put()` and `pgbully.kv_delete()` wait for a majority
  of the members to hold a write before returning `NULL` instead of `true`.
  `0` does not wait for the peers at all: a write then returns `true` only
  when the leader alone is a majority (a one-node cluster). Set it per
  transaction with, for example, `SET LOCAL pgbully.kv_write_timeout =
  '500ms'`. See
  [what a write's result means](cluster-api.md#what-a-writes-result-means).
- On the leader it also bounds the push at commit: once a commit has spent
  this long (and at least `pgbully.connect_timeout`) pushing to the peers,
  it leaves the rest of the rows for them to catch up; see
  [push at commit](../concepts/replication.md#push-at-commit).
- On a follower it also bounds how long a held write whose outcome the
  follower never heard is kept before catch-up drops it; see
  [pending rows](../concepts/replication.md#pending-rows).

## Behavior

### `pgbully.enabled`

- **Type:** boolean · **Default:** `on` · **Context:** sighup (reload)
- When `off`, the worker stops taking part: it gives up any leadership,
  reports `follower`, answers election messages as not taking
  part, and ignores its election timer. The node stays in the membership. See
  [draining a node](cluster-operations.md#draining-a-node).

### `pgbully.log_level`

- **Type:** enum (`debug`, `info`, `warn`, `error`) · **Default:** `info` ·
  **Context:** sighup (reload)
- Which of pgBully's own messages, from the election worker and membership
  handling, reach the server log. `debug` adds one line per worker cycle, as
  `pgbully.set_debug(true)` does; `info` logs elections, leadership changes
  and membership changes; `warn` keeps only warnings; `error` keeps only
  errors. `warning` is accepted for `warn`. PostgreSQL's own
  `log_min_messages` still applies on top. See
  [logs](../operations/monitoring.md#logs).

## Tuning the timeouts

The election timeout decides how quickly the cluster reacts to a failed
leader and how tolerant it is of a slow network:

```text
time to a new leader  ~  election_timeout  +  time to contact the higher-id members
```

The leader contacts its members **one at a time**, and a member that does
not answer can cost up to the connect bound (at least 2 seconds, see
[`pgbully.connect_timeout`](#pgbullyconnect_timeout)) before the next is
tried. One heartbeat round therefore takes up to about

```text
heartbeat_interval  +  (unreachable members)  x  max(2s, connect_timeout)
```

and the election timeout must cover it, or every healthy follower starts an
election whenever some other member is down. Keep:

```text
election_timeout  >  heartbeat_interval  +  max(2s, connect_timeout)
```

with room to spare for each member you expect may be down at the same time.
There is no benefit in making `connect_timeout` smaller than
`heartbeat_interval`: below 2 seconds it only shortens the statement timeout.

| Goal | Settings |
|---|---|
| Fast failover (reliable LAN, members rarely down) | `heartbeat_interval = 250ms`, `election_timeout = 3s` |
| Balanced (the defaults) | `heartbeat_interval = 1s`, `election_timeout = 5s` |
| Tolerant (WAN, jittery links) | `heartbeat_interval = 2s`, `election_timeout = 15s` |

Setting `election_timeout` too close to a heartbeat round causes needless
elections and a climbing term; setting it too high delays failover.

### Why the defaults are 1 s and 5 s

Consensus systems often default to a 100 ms heartbeat and a 1 s election
timeout. pgBully does not:

- **A heartbeat is a SQL call.** Each is a libpq round trip that runs
  `pgbully.rpc_heartbeat()` in a backend on the member, not a packet on a
  dedicated socket. Ten a second to every member is real load.
- **Heartbeats go out one member at a time,** and an unreachable member can
  cost 2 seconds of connect time, so a 1 s election timeout would start
  elections across the cluster whenever any one member was down.
- **5 s covers that:** a 1 s heartbeat plus the 2 s connect floor, with room
  for a slow round.

## Applying changes

| Parameters | How to apply |
|---|---|
| `pgbully.node_id`, `pgbully.name`, `pgbully.initial_cluster_state`, `pgbully.data_dir` (and `shared_preload_libraries`) | edit, then **restart** |
| `pgbully.kv_write_timeout` | `SET` in a session, or edit and reload |
| everything else | edit or `ALTER SYSTEM`, then `SELECT pg_reload_conf()` |

### Membership after startup

`pgbully.nodes` and `pgbully.initial_cluster` only seed the membership.
`pgbully.add_node()` and `pgbully.remove_node()`, run on the leader, change
it for the whole cluster, and every node saves the result in
`pgbully.members` in its data directory (or `pgbully.data_dir`). From then
on that file is the membership: a restart reads it back and a reload leaves
it alone. To start again from the configuration, stop the node, delete
`pgbully.members`, and start it. See
[cluster operations](cluster-operations.md#adding-and-removing-nodes).

## Example: three-node cluster

```ini
# ===== the same on all three nodes =====
shared_preload_libraries = 'pgbully'
pgbully.nodes = '1: host=db1 port=5432 dbname=postgres, 2: host=db2 port=5432 dbname=postgres, 3: host=db3 port=5432 dbname=postgres'
pgbully.heartbeat_interval = '1s'
pgbully.election_timeout   = '5s'

# ===== one line per node =====
pgbully.node_id = 1      # db1
pgbully.node_id = 2      # db2
pgbully.node_id = 3      # db3
```

The same cluster with named members:

```ini
# ===== the same on all three nodes =====
shared_preload_libraries = 'pgbully'
pgbully.initial_cluster = 'db1=host=db1 port=5432 dbname=postgres, db2=host=db2 port=5432 dbname=postgres, db3=host=db3 port=5432 dbname=postgres'

# ===== one line per node =====
pgbully.name = 'db1'     # becomes node 1
pgbully.name = 'db2'     # becomes node 2
pgbully.name = 'db3'     # becomes node 3
```
