# Best practices

Recommendations for running pgBully in production. The reasoning behind
them is in [concepts](../concepts/index.md); the hard limits are in
[limits](limits.md).

## Size the cluster

- **Use an odd number of nodes, three or five.** The election works with any
  number, but the key/value store and the log count a majority of the
  configured members: three nodes tolerate one down, five tolerate two, and
  a fourth node adds load without adding tolerance.
- pgBully accepts up to 64 members. Every heartbeat is a SQL call to each
  member in turn, so large clusters lengthen a heartbeat round; most
  deployments use three to seven.
- **Choose ids deliberately.** The highest reachable id always leads and
  takes leadership back when it returns. Give the highest id to the node you
  want leading in normal operation, and expect a leadership change every time
  that node restarts.
- **Run pgBully on primaries.** The worker starts only once recovery has
  finished, so a physical standby does not take part. Each member is an
  independent server with its own copy of the store and the log.

## Tune the timeouts for your network

Start from the defaults (`heartbeat_interval = 1s`, `election_timeout =
5s`). Lower them only on a reliable network, and keep the election timeout
above a heartbeat round plus the 2-second connect floor, with a margin for
each member that may be down at once. The rule and a table of starting
points are in
[tuning the timeouts](../user-guide/configuration.md#tuning-the-timeouts).

Watch `elections_started` and `pgbully.term()` after a change: a term that
keeps climbing while every node is up means the timeouts are too tight.

## The network

- Peers use ordinary libpq connections to the PostgreSQL port. Each node
  must accept connections from every other node, **and from itself** through
  its own membership entry (the leader stores its own log entries that way).
- Peer connections show up in `pg_stat_activity` with
  `application_name = 'pgbully'`. Budget for them in `max_connections`: the
  worker on each node keeps one connection to every other member, and
  backends that write to or read from the store open their own.
- On an untrusted network, require TLS and verify the server in each
  connection string (`sslmode=verify-full` and `sslrootcert`), and use
  `hostssl` lines in `pg_hba.conf`. `pgbully.add_node()` copies only `dbname`
  and `user` into the connection strings it builds, so set TLS options for
  nodes added at runtime through the server's environment (`PGSSLMODE`,
  `PGSSLROOTCERT`) or a service file.
- Prefer a network where a down host is refused quickly over one that drops
  packets: a dropped connection attempt costs the full connect timeout.

## A role for peer traffic

Peers can connect as a superuser, which is simplest, but a dedicated role
limits what a leaked password can do. On every node:

```sql
CREATE ROLE repl LOGIN PASSWORD 'change-me';
```

Grant it the `rpc_*` handlers and the tables they write, using the
statements in
[the role peers connect as](../user-guide/sql-functions.md#the-role-peers-connect-as),
after `CREATE EXTENSION pgbully`. Then allow it in `pg_hba.conf`, for the
cluster's addresses and the database in the connection strings:

```text
hostssl  postgres  repl  10.0.0.0/24  scram-sha-256
```

Name the role in every connection string (`user=repl`), and put its password
in the `~/.pgpass` of the operating-system user that runs PostgreSQL (or in
the file `PGPASSFILE` names in the server's environment), since it is the
server that opens these connections:

```text
*:5432:postgres:repl:change-me
```

Grant applications only what they need: the read functions are executable
by every role, and writers such as `kv_put()` or `add_node()` should be
granted to the specific roles that call them. The full list is in
[permissions](../user-guide/sql-functions.md#permissions).

## Backups

- **Logical backups.** `pg_dump` of the database that holds the extension
  includes the contents of `pgbully.kv`, `pgbully.kv_state`, `pgbully.log` and
  `pgbully.log_state`, so the store and the log can be restored with the rest
  of the database. Restore them into one node and let the others catch up,
  or rebuild the store on the leader; do not restore different dumps into
  different members of a running cluster.
- **Physical backups.** A base backup or snapshot of the data directory also
  carries `pgbully.term` and `pgbully.members` (unless `pgbully.data_dir`
  points elsewhere). A member restored from one rejoins like a node that was
  down: it catches the store, the log and the membership up from the leader.
- **Cloning a node.** If you build a new member from a copy of another
  member's data directory, delete `pgbully.members` from the copy before
  starting it. Otherwise it starts from the source node's saved membership,
  ignoring its own configuration and `pgbully.initial_cluster_state`. A
  freshly initialized data directory, as in
  [joining a running cluster](../user-guide/cluster-operations.md#joining-a-running-cluster),
  is the simplest and the tested path.

## Test failover before you rely on it

On a staging cluster configured like production:

1. Stop the leader abruptly (`pg_ctl stop -m immediate`, or power off the
   host) and time how long the others take to agree on a new leader. Expect
   about `election_timeout` plus a heartbeat round.
2. Start it again and confirm it takes leadership back, and that your
   application follows both changes.
3. Partition the network (a firewall rule between two groups of nodes) and
   confirm that your application's fence holds while both sides report a
   leader; see [split brain](../concepts/split-brain.md#fencing-in-your-application).
   After healing, compare `pgbully.endpoint_hashkv` across nodes.
4. Drain a node with `pgbully.enabled = off`, and add and remove a node, as
   in [cluster operations](../user-guide/cluster-operations.md).

`test/integration.sh` in the source tree runs steps 1 and 2 against three
throwaway servers and is a useful starting point; see
[testing](../development/testing.md).
