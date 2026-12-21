# Configuration

All configuration is done through GUC parameters in `postgresql.conf` (or via
`ALTER SYSTEM`). pgBully reserves the `pgbully.` prefix.

## Parameters

### `pgbully.node_id`

- **Type:** integer · **Default:** `0` · **Context:** `POSTMASTER` (restart)
- The unique identity of this node within the cluster. Must match exactly
  one entry in `pgbully.nodes`. `0` means "take it from `pgbully.name`"; if
  both are set and disagree, `pgbully.node_id` wins and a warning is logged.
- **Higher ids win elections.** Choose ids deliberately: the node you most
  want to be leader under normal conditions should have the highest id.

### `pgbully.nodes`

- **Type:** string · **Default:** `''` · **Context:** `SIGHUP` (reload)
- The full cluster membership, as a comma-separated list of
  `id: conninfo` entries:

  ```ini
  pgbully.nodes = '1: host=10.0.0.1 port=5432 dbname=postgres user=repl,
                   2: host=10.0.0.2 port=5432 dbname=postgres user=repl,
                   3: host=10.0.0.3 port=5432 dbname=postgres user=repl'
  ```

- The `conninfo` is a standard libpq connection string. It **should** include
  `dbname` (the database where `CREATE EXTENSION pgbully` was run) and enough
  to authenticate (e.g. `user`, and a `.pgpass`/`password` as appropriate).
- The same list must be configured on **every** node. The entry whose id
  equals `pgbully.node_id` describes this node and is never contacted.
- Changing this value and issuing `SELECT pg_reload_conf()` re-reads the
  membership and drops cached peer connections — no restart needed.
- Limits: up to 64 nodes; each conninfo up to 511 bytes.

### `pgbully.name`

- **Type:** string · **Default:** `''` · **Context:** `POSTMASTER` (restart)
- This member's name in `pgbully.initial_cluster`. When `pgbully.node_id` is
  `0`, the node takes the id that name has there. Cannot contain `=`, `:`,
  `,` or white space.

### `pgbully.initial_cluster`

- **Type:** string · **Default:** `''` · **Context:** `SIGHUP` (reload)
- The membership as named members, an alternative to `pgbully.nodes`:
  a comma-separated list of `name=conninfo` or `id:name=conninfo` entries.

  ```ini
  pgbully.name            = 'db2'
  pgbully.initial_cluster = 'db1=host=10.0.0.1 port=5432 dbname=postgres,
                             db2=host=10.0.0.2 port=5432 dbname=postgres,
                             db3=host=10.0.0.3 port=5432 dbname=postgres'
  ```

- **How names map to ids.** Without explicit ids, members are numbered `1`,
  `2`, `3`, … in list order, so every node must list them in the *same
  order*, and a later entry outranks an earlier one in elections (`db3` above
  leads). With `id:name=conninfo` the ids are yours to choose:
  `'10:db1=host=…, 20:db2=host=…'`. Either every entry carries an id or none
  does. The name is everything before the first `=`; the rest of the entry is
  the libpq conninfo, `=` signs and all.
- If `pgbully.nodes` is also set, it wins and a warning is logged.
- Like `pgbully.nodes`, this only seeds the membership; see
  [Membership after startup](#membership-after-startup).

### `pgbully.initial_cluster_state`

- **Type:** enum (`new`, `existing`) · **Default:** `new` · **Context:** `POSTMASTER` (restart)
- `new`: the node starts as a member of the cluster its configuration
  describes and takes part in elections at once.
- `existing`: the node is **joining a cluster that is already running**. If
  it has no saved membership it starts passive: it takes no part in elections
  (it answers election messages as not participating) and does not elect
  itself, even if it has the highest id. It waits until the leader's
  `pgbully.add_node()` hands it the membership; from then on it is an ordinary
  member, catches the key/value store up from the cluster, and — having saved
  the list — starts normally after a restart. See
  [operations.md](operations.md#add-or-remove-a-node).

### `pgbully.data_dir`

- **Type:** string · **Default:** `''` · **Context:** `POSTMASTER` (restart)
- Directory for pgBully's own files, `pgbully.term` and `pgbully.members`.
  Empty means the PostgreSQL data directory; a relative path is taken from the
  data directory. The directory is created at startup if it does not exist.

### `pgbully.log_level`

- **Type:** enum (`debug`, `info`, `warn`, `error`) · **Default:** `info` · **Context:** `SIGHUP`
- Which of pgBully's own messages — from the election worker and membership
  handling — reach the server log. `debug` adds one line per worker cycle, as
  `pgbully.set_debug(true)` does; `info` logs elections, leadership changes
  and membership changes; `warn` keeps only warnings; `error` keeps only
  errors. `warning` is accepted for `warn`. PostgreSQL's own `log_min_messages`
  still applies on top.

### `pgbully.heartbeat_interval`

- **Type:** integer (ms) · **Default:** `1000` (`1s`) · **Range:** `50` – `600000` · **Context:** `SIGHUP`
- How often the leader sends a heartbeat to every peer. Smaller values detect
  a dead leader faster but generate more traffic.

### `pgbully.election_timeout`

- **Type:** integer (ms) · **Default:** `5000` (`5s`) · **Range:** `100` – `3600000` · **Context:** `SIGHUP`
- How long a follower will go without hearing from the leader before it starts
  an election. **Must be comfortably larger than `heartbeat_interval`** — a
  common rule of thumb is 3–5× — so that a single dropped heartbeat does not
  trigger an unnecessary election.

### `pgbully.connect_timeout`

- **Type:** integer (ms) · **Default:** `2000` (`2s`) · **Range:** `100` – `60000` · **Context:** `SIGHUP`
- Upper bound on the time spent contacting a single peer (used both as libpq's
  `connect_timeout` and as a server-side `statement_timeout` on the RPC call).
  Keep it well below `election_timeout`, since an election may contact several
  peers in sequence.

### `pgbully.kv_write_timeout`

- **Type:** integer (ms) · **Default:** `5000` (`5s`) · **Range:** `0` – `3600000` · **Context:** `USERSET`
- How long `pgbully.kv_put()` and `pgbully.kv_delete()` wait for a majority of
  the configured nodes to hold a write before returning `NULL` instead of
  `true`. `0` does not wait for the peers at all: a write then returns `true`
  only when the leader alone is a majority (a one-node cluster). Any session
  may set it, for example `SET LOCAL pgbully.kv_write_timeout = '500ms'` for
  one transaction. On a follower it also bounds how long a held write whose
  outcome it never heard is kept before catch-up drops it. See
  [what a write's result means](cluster-api.md#what-a-writes-result-means).

### `pgbully.enabled`

- **Type:** boolean · **Default:** `on` · **Context:** `SIGHUP`
- When `off`, the worker stops participating: it relinquishes any leadership,
  reports `follower` with no leader, and ignores election timers. Useful for
  draining a node for maintenance without removing it from `pgbully.nodes`.

All four timeouts carry PostgreSQL's millisecond unit, so `'250ms'`, `'2s'`
and `'1min'` are all accepted and `SHOW` reports them in the friendliest unit.
A value outside the range above is rejected when the configuration is loaded.

## Tuning the timeouts

The two timers determine how quickly the cluster reacts to a failed leader and
how tolerant it is of transient network blips. The trade-off:

```
detection time after a leader dies  ≈  election_timeout
                                        + (time to ping higher nodes)
```

Guidelines:

| Goal | Setting |
|---|---|
| Fast failover (LAN, reliable) | `heartbeat_interval = 250ms`, `election_timeout = 1s` |
| Balanced (default) | `heartbeat_interval = 1s`, `election_timeout = 5s` |
| Tolerant (WAN, jittery) | `heartbeat_interval = 2s`, `election_timeout = 15s` |

Always keep the inequality:

```
connect_timeout  <  heartbeat_interval  <<  election_timeout
```

Setting `election_timeout` too close to `heartbeat_interval` causes spurious
elections (and term churn) whenever a heartbeat is briefly delayed. Setting it
too high delays failover.

### Why the defaults are 1 s and 5 s

Consensus systems commonly default to a 100 ms heartbeat and a 1 s election
timeout. pgBully deliberately does not:

- **A heartbeat is a SQL call.** Each one is a libpq round trip that runs
  `pgbully.rpc_heartbeat()` in a backend on the follower, not a packet on a
  dedicated socket. Ten of them a second to every peer is real load for no
  gain in an election protocol that does not replicate a log.
- **Heartbeats go out one peer at a time.** The leader's worker contacts its
  peers in sequence, and a peer that does not answer costs up to
  `connect_timeout` before the next one is tried. libpq counts
  `connect_timeout` in whole seconds, with an effective floor of 2 s, so a
  single dead follower can stretch one heartbeat round past 2 s. With a 1 s
  election timeout every healthy follower would then give up on the leader
  and start an election whenever any one member is down.
- **The election timeout has to cover that.** 5 s is more than a 1 s
  heartbeat plus the 2 s connect floor, with room for a slow round.

On a reliable LAN with every member up you can go lower (see the table
above), but keep `election_timeout` above `heartbeat_interval` plus
`connect_timeout`.

## Applying changes

| Parameter | How to apply |
|---|---|
| `pgbully.node_id`, `pgbully.name`, `pgbully.initial_cluster_state`, `pgbully.data_dir` | Edit `postgresql.conf`, **restart** |
| everything else | Edit / `ALTER SYSTEM`, then `SELECT pg_reload_conf()` |

After a reload, pgBully re-parses `pgbully.nodes` and discards cached peer
connections so new conninfo strings take effect immediately — as long as the
membership has never been changed at runtime.

### Membership after startup

`pgbully.nodes` (or `pgbully.initial_cluster`) only seeds the membership. `pgbully.add_node()` and
`pgbully.remove_node()`, run on the leader, change it for the whole cluster
and every node saves the result in `pgbully.members` in the data directory
(or `pgbully.data_dir`).
From then on that file is the membership: a restart reads it back and a
reload leaves it alone. To start again from `pgbully.nodes`, stop the node,
delete `pgbully.members`, and start it. See [cluster-api.md](cluster-api.md).

`pgbully.set_debug()` is not a GUC either: it toggles verbose worker logging
at runtime.

## Example: three-node cluster

```ini
# ===== common to all three nodes =====
shared_preload_libraries = 'pgbully'
pgbully.nodes = '1: host=db1 port=5432 dbname=postgres,
                 2: host=db2 port=5432 dbname=postgres,
                 3: host=db3 port=5432 dbname=postgres'
pgbully.heartbeat_interval = '1s'
pgbully.election_timeout   = '5s'

# ===== per node (only this line differs) =====
pgbully.node_id = 1      # db1
pgbully.node_id = 2      # db2
pgbully.node_id = 3      # db3
```

The same cluster with named members:

```ini
# ===== common to all three nodes =====
shared_preload_libraries = 'pgbully'
pgbully.initial_cluster = 'db1=host=db1 port=5432 dbname=postgres,
                           db2=host=db2 port=5432 dbname=postgres,
                           db3=host=db3 port=5432 dbname=postgres'

# ===== per node (only this line differs) =====
pgbully.name = 'db1'     # node 1
pgbully.name = 'db2'     # node 2
pgbully.name = 'db3'     # node 3
```
