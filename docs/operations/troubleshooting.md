# Troubleshooting

Start with the server log (`grep 'pgbully:'`) and with:

```sql
SELECT * FROM pgbully.status();
SELECT pgbully.test();
```

`pgbully.test()` checks the three things the worker needs before it does
anything: shared memory is attached, the node has an id, and that id is in
the membership it holds. It returns `false` with a warning naming the first
check that failed.

## `ERROR: pgbully is not active`

The library is not loaded: `pgbully` is missing from
`shared_preload_libraries`, or the server was not restarted after it was
added. Fix the setting and restart; a reload is not enough.

## The server does not start after configuring pgBully

Look for `syntax error in file ".../postgresql.conf"`. A quoted value in
`postgresql.conf` cannot span lines, so a membership list split over several
lines is rejected. Write `pgbully.nodes` or `pgbully.initial_cluster` on one
line. A malformed list (a missing `:`, a duplicate id or name, mixed explicit
and positional ids) is reported as an invalid value for that parameter.

## The worker is not running

Look for `pgbully: election worker started` in the log. If it is absent, the
library did not load; check `shared_preload_libraries` and the log for load
errors. The worker does not start on a server in recovery. PostgreSQL
restarts it 5 seconds after a crash. `pgbully.get_worker_state()` reports
`RUNNING` only when the worker is up and `pgbully.enabled` is on.

## `node N is not listed in pgbully.nodes; worker is idle`

The node's id does not appear in the membership it holds. Either
`pgbully.node_id` (or `pgbully.name`) does not match an entry in
`pgbully.nodes` (or `pgbully.initial_cluster`), or the node was removed with
`pgbully.remove_node()`. Once the membership has been changed at runtime,
the node reads its list from `pgbully.members`, not from the configuration;
see [membership after startup](../user-guide/configuration.md#membership-after-startup).

## No leader is ever elected

- Check `pgbully.test()` on every node.
- Check that the nodes can connect to each other: from each node, run
  `psql` with the *exact* connection string from the membership, as the
  operating-system user that runs PostgreSQL (the server makes these
  connections, so its `~/.pgpass` is the one that counts). Check
  `pg_hba.conf`, passwords and TLS settings.
- Check that `CREATE EXTENSION pgbully` ran in the database each connection
  string names; otherwise the `rpc_*` calls fail and the peer looks
  unreachable.
- If peers connect as a non-superuser, look for `permission denied for
  function rpc_...` in the *receiving* node's log, and grant what is listed
  in [the role peers connect as](../user-guide/sql-functions.md#the-role-peers-connect-as).
- A node started with `pgbully.initial_cluster_state = 'existing'` never
  elects itself; see [below](#a-new-node-stays-passive).

## Elections keep happening and the term keeps climbing

The election timeout is too short for a heartbeat round, or the network is
dropping heartbeats. A member that is down makes every round longer, because
the leader waits up to the connect timeout (at least 2 seconds) for it before
moving on. Raise `pgbully.election_timeout` until it comfortably exceeds
`heartbeat_interval` plus 2 seconds for each member that may be down; see
[tuning the timeouts](../user-guide/configuration.md#tuning-the-timeouts).
`pgbully.set_debug(true)` shows the heartbeat age on every worker cycle.

## Two nodes report themselves as leader

Either the network is partitioned, or a node cannot see the leader while the
leader can see it. Check `pgbully.peers()` from each side: a one-way path (A
reaches B but B does not reach A) keeps a lower-id node from hearing the
higher-id leader. Once connectivity is restored, the term resolves it; see
[split brain](../concepts/split-brain.md). A node removed while it was down
can report itself as leader of its old membership for a moment when it
returns; the members tell it to step down, it picks up their newer list, and
goes idle.

## A new node stays passive

A node with `pgbully.initial_cluster_state = 'existing'` and no saved
membership logs `node N is joining an existing cluster; waiting for the
leader to add it` and waits for `pgbully.add_node()` on the leader. Run it
there; see [joining a running cluster](../user-guide/cluster-operations.md#joining-a-running-cluster).

## `kv_put()` returns `NULL`

No majority of the configured members held the write within
`pgbully.kv_write_timeout`. Members that are down still count toward the
majority's size. The write is still part of your transaction and is applied
if it commits. Check which members are reachable from the leader, and
`pgbully.get_command_status()` for how many held it (`acked` against
`needed`). See
[what a write's result means](../user-guide/cluster-api.md#what-a-writes-result-means).

## `cannot store a key: this node is not the leader`

Writes are accepted only on the leader, and the error names it. If it says
`no leader is known`, an election is in progress or the cluster cannot elect;
wait and retry, or see [no leader is ever elected](#no-leader-is-ever-elected).

## `could not store log entry N on this node`

The leader stores its own log entries over a connection to its own
membership entry. That connection failed: check that the node can connect
to itself with that connection string, and that the role it names may write
`pgbully.log`.

## A follower returns old values

Reads are local. A follower catches up from the leader before answering a
read when it learns from a heartbeat that it is behind, but not in a
read-only transaction or for a role without write access to the tables. Use
`pgbully.kv_sync()` or `pgbully.log_sync_with_leader()` to pull at once, and
compare `pgbully.endpoint_hashkv` with the leader's. If the hashes stay
different for more than a few heartbeats after a partition heals, see
[detecting divergence](../concepts/split-brain.md#detecting-divergence).
