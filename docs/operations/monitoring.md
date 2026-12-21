# Monitoring

What to watch on a running cluster, and where to find it. The functions and
views named here are documented in
[SQL functions](../user-guide/sql-functions.md) and the
[cluster-manager API](../user-guide/cluster-api.md); every role can read
them once it has `USAGE` on the `pgbully` schema.

## Node status

`pgbully.status()` is the first stop on any node:

```sql
SELECT * FROM pgbully.status();
```

Useful checks built on it and its neighbours:

```sql
-- Does this node lead?
SELECT pgbully.is_leader();

-- How long since this follower heard from the leader?
SELECT heartbeat_age_ms FROM pgbully.status();

-- Which members does the leader find unreachable? (run on the leader)
SELECT node_id, last_seen
FROM   pgbully.peers()
WHERE  NOT reachable AND NOT is_self;
```

## Cluster status

The quickest whole-cluster view is `pgbully.member_list`, which marks each
member `leader`, `follower` or `unavailable`:

```sql
SELECT * FROM pgbully.member_list;
```

Run it, and the `pgbully.peers()` query above, **on the leader**. The leader
contacts every member on every heartbeat, so its reachability data is
current. A follower contacts only higher-id members, and only during an
election, so its view of the other followers can be out of date in either
direction.

The same facts are available under the cluster-manager names, for
monitoring that already speaks that interface:

```sql
SELECT * FROM pgbully.get_cluster_status();
SELECT * FROM pgbully.cluster_overview;
SELECT * FROM pgbully.worker_status;
```

## Replication status

```sql
-- Key/value store: version, entry counts, and a checksum of the live rows.
-- Equal hashes on two nodes mean they hold the same keys and values.
SELECT * FROM pgbully.kv_store_status;
SELECT endpoint, hash, hash_revision FROM pgbully.endpoint_hashkv;

-- Replicated log: size, last index, commit index, applied index.
SELECT * FROM pgbully.log_status;

-- The last 128 writes and membership changes on this node, and how each ended.
SELECT command_type, key, node_id, status, error_message, acked, needed
FROM   pgbully.get_command_status();
```

`get_command_status()` lives in shared memory, per node, and starts empty
when PostgreSQL restarts. A key/value write that stays `proposed` after its
transaction committed reached fewer than a majority of members; they pick it
up when they next catch up.

## Suggested alerts

| Condition | How to check | Meaning |
|---|---|---|
| No leader | `pgbully.leader() IS NULL` for longer than a few election timeouts | the cluster cannot elect; see [troubleshooting](troubleshooting.md#no-leader-is-ever-elected) |
| More than one leader | `pgbully.is_leader()` true on more than one node | a partition, or one still healing; see [split brain](../concepts/split-brain.md) |
| Stale heartbeat on a follower | `heartbeat_age_ms` above `pgbully.election_timeout` | the leader is gone or unreachable from this node |
| Election churn | `elections_started` or `pgbully.term()` climbing steadily | timeouts too tight or a flapping network; see [tuning the timeouts](../user-guide/configuration.md#tuning-the-timeouts) |
| Member down | `unavailable` in `pgbully.member_list` on the leader, persisting | investigate that node or the network path to it |
| Key/value divergence | `endpoint_hashkv.hash` differs between nodes for longer than a heartbeat or two | a node is behind and not catching up, or cannot reconcile with the leader after a partition; see [split brain](../concepts/split-brain.md#detecting-divergence) |
| Worker down | `pgbully.get_worker_state() <> 'RUNNING'` | the worker is not running, or `pgbully.enabled` is off |

## Logs

pgBully logs elections, leadership changes and membership changes at `LOG`
level, each message prefixed with `pgbully:`:

```text
LOG:  pgbully: election worker started for node 3
LOG:  pgbully: loaded 3 cluster node(s) from pgbully.nodes, this node is 3
LOG:  pgbully: node 2 starting election
LOG:  pgbully: node 3 won election, becoming leader (term 4)
LOG:  pgbully: node 2 deferring to a higher-id peer
LOG:  pgbully: node 5 stepping down; observed higher term 7 from node 6
WARNING:  pgbully: node 4 is not listed in pgbully.nodes; worker is idle
```

`grep 'pgbully:'` over the server log gives the node's election history.
[`pgbully.log_level`](../user-guide/configuration.md#pgbullylog_level)
chooses how much of this is logged.

To see what a stuck worker is doing, turn on one line per worker cycle with
`pgbully.set_debug(true)` (or `pgbully.log_level = debug`):

```text
LOG:  pgbully: state=follower term=7 leader=3 heartbeat_age=214ms election=no
```

That is a line every fraction of a second, so turn it off again with
`pgbully.set_debug(false)` when you have what you need.
