# Quick start

This page brings up a three-node cluster on three hosts, `db1`, `db2` and
`db3`, elects a leader, replicates a key, and fails the leader over. It takes
a few minutes once pgBully is [installed](installation.md) on all three.

To try the same thing on one machine, follow the
[tutorial](../user-guide/tutorial.md) instead.

## 1. Let the nodes reach each other

Peers talk to each other with ordinary libpq connections to the PostgreSQL
port, so each node must accept connections from the other two, and from
itself, into the database named in the connection strings. This example uses
the `postgres` database and role.

In `pg_hba.conf` on every node, allow the cluster's addresses (adjust the
network to yours):

```text
host  postgres  postgres  10.0.0.0/24  scram-sha-256
```

The connections are made by the server itself, so the password goes in the
`~/.pgpass` of the operating-system user that runs PostgreSQL on every node:

```text
*:5432:postgres:postgres:secret
```

[Best practices](../operations/best-practices.md#a-role-for-peer-traffic)
shows how to use a dedicated, non-superuser role instead.

## 2. Configure the three nodes

Add the same lines to `postgresql.conf` on every node:

```ini
listen_addresses         = '*'
shared_preload_libraries = 'pgbully'
pgbully.nodes = '1: host=db1 port=5432 dbname=postgres user=postgres, 2: host=db2 port=5432 dbname=postgres user=postgres, 3: host=db3 port=5432 dbname=postgres user=postgres'
```

and one line that differs per node:

```ini
pgbully.node_id = 1      # on db1
pgbully.node_id = 2      # on db2
pgbully.node_id = 3      # on db3
```

The default timings (a heartbeat every second, an election after five
seconds of silence) suit most networks; see
[tuning the timeouts](../user-guide/configuration.md#tuning-the-timeouts).

## 3. Start the cluster

Restart PostgreSQL on each node, then create the extension on each:

```sql
CREATE EXTENSION pgbully;
```

Within a few seconds the highest id, node 3, leads. Ask any node:

```sql
SELECT node_id, state, leader_id, term FROM pgbully.status();
```

```text
 node_id |  state   | leader_id | term
---------+----------+-----------+------
       1 | follower |         3 |    1
```

The term may be higher than 1 if the nodes started at different times and a
lower node led briefly. The whole cluster, as seen from the leader:

```sql
SELECT * FROM pgbully.member_list;
```

```text
 memberID |  peerURLs  | clientURLs |  status
----------+------------+------------+----------
 1        | db1:5432   | db1:5432   | follower
 2        | db2:5432   | db2:5432   | follower
 3        | db3:5432   | db3:5432   | leader
```

## 4. Write on the leader, read on a follower

On `db3`, the leader:

```sql
SELECT pgbully.kv_put('app/mode', 'active');
```

```text
 kv_put
--------
 t
```

`t` means a majority of the nodes held the write before the call returned;
it became visible on them when the statement's transaction committed. On
`db1`:

```sql
SELECT pgbully.kv_get('app/mode');
```

```text
 kv_get
--------
 active
```

A write on a follower is refused, and the error names the leader:

```text
ERROR:  cannot store a key: this node is not the leader
DETAIL:  Node 3 currently leads the cluster.
HINT:  Key/value writes must be issued on the leader.
```

## 5. Fail the leader over

Stop PostgreSQL on `db3`. After `pgbully.election_timeout` (five seconds by
default), node 2 takes over:

```sql
-- on db1
SELECT pgbully.leader();     -- 2
```

The key written earlier is still readable on `db1` and `db2`, and node 2 now
accepts writes. Start `db3` again: it runs an election as soon as its worker
starts and, having the highest id, takes leadership back. A write made on
node 2 while `db3` was down reaches `db3` when it returns.

## Next steps

- The [tutorial](../user-guide/tutorial.md) covers the replicated log and
  adding and removing nodes.
- [Using leadership in an application](../user-guide/cluster-operations.md#using-leadership-in-an-application)
  shows how to act on `pgbully.is_leader()`.
- [Split brain](../concepts/split-brain.md) explains what pgBully does, and
  does not do, when the network partitions.
