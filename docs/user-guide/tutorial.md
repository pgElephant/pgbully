# Tutorial

This walkthrough runs a pgBully cluster on one machine: three PostgreSQL
servers on ports 5501, 5502 and 5503, and later a fourth on 5504. It covers
the election, failover and the bully's return, the key/value store, the
replicated log, a node joining the running cluster, draining a node, and
removing one.

It needs pgBully [installed](../getting-started/installation.md) into the
PostgreSQL whose `pg_config` is first on your `PATH`, and ports 5501 to 5504
free. Everything lives under one directory that you delete at the end. The
servers trust every local connection, which is fine for a tutorial and wrong
for anything else.

## 1. Create three servers

```bash
export PATH="$(pg_config --bindir):$PATH"
BASE="$HOME/pgbully-tutorial"
mkdir -p "$BASE"

NODES=""
for n in 1 2 3; do
    NODES="$NODES${NODES:+, }$n: host=127.0.0.1 port=550$n dbname=postgres user=$USER"
done

for n in 1 2 3; do
    initdb -D "$BASE/n$n" -A trust >/dev/null
    cat >> "$BASE/n$n/postgresql.conf" <<EOF
port = 550$n
listen_addresses = '127.0.0.1'
unix_socket_directories = '$BASE'
shared_preload_libraries = 'pgbully'
pgbully.node_id = $n
pgbully.nodes = '$NODES'
pgbully.heartbeat_interval = '500ms'
pgbully.election_timeout = '3s'
EOF
    pg_ctl -D "$BASE/n$n" -l "$BASE/n$n.log" -w start
    psql -h 127.0.0.1 -p 550$n -d postgres -c 'CREATE EXTENSION pgbully'
done
```

`postgresql.conf` does not allow a quoted value to span lines, so the
membership is built as one line. A shorter heartbeat and election timeout
than the defaults make failover quick to watch; [tuning the timeouts](configuration.md#tuning-the-timeouts)
explains the trade-off. A small helper runs a query on node *n*:

```bash
q() { psql -h 127.0.0.1 -p "550$1" -d postgres -XAtc "$2"; }
```

## 2. The election

Every worker runs an election when it starts. The highest id, 3, wins:

```bash
for n in 1 2 3; do q $n "SELECT node_id, state, leader_id FROM pgbully.status()"; done
```

```text
1|follower|3
2|follower|3
3|leader|3
```

`pgbully.status()` also reports the term and the election counters; see
[SQL functions](sql-functions.md#pgbullystatus-record). The leader's view of
the whole cluster:

```bash
q 3 "SELECT * FROM pgbully.member_list"
```

```text
1|127.0.0.1:5501|127.0.0.1:5501|follower
2|127.0.0.1:5502|127.0.0.1:5502|follower
3|127.0.0.1:5503|127.0.0.1:5503|leader
```

## 3. Failover and the bully's return

Kill the leader:

```bash
pg_ctl -D "$BASE/n3" -m immediate stop
sleep 4
q 1 "SELECT pgbully.leader()"            # 2
grep 'pgbully:' "$BASE/n2.log" | tail -3
```

Node 2 heard no heartbeat for three seconds, found no higher node alive, and
took over at a new term:

```text
LOG:  pgbully: node 2 starting election
LOG:  pgbully: node 2 won election, becoming leader (term 3)
```

You may see node 2 win twice in a row: node 1's own election asks node 2,
the higher id, to run one too. Each win increments the term.

Start node 3 again. Its worker runs an election as soon as it starts, finds
no higher node, and takes leadership back:

```bash
pg_ctl -D "$BASE/n3" -l "$BASE/n3.log" -w start
sleep 2
for n in 1 2 3; do q $n "SELECT pgbully.leader(), pgbully.term()"; done
```

All three report leader 3 at the same, higher term. The term numbers you see
depend on timing; what matters is that they agree and only ever grow. The
term is saved in `pgbully.term` in each data directory, so a restarted node
never goes back to an old one.

## 4. The key/value store

Writes go to the leader:

```bash
q 3 "SELECT pgbully.kv_put('app/mode', 'active')"          # t
q 3 "SELECT pgbully.kv_put('app/owner', 'node-2')"         # t
q 1 "SELECT pgbully.kv_get('app/mode')"                    # active
q 2 "SELECT pgbully.kv_list_keys()"                        # ["app/mode","app/owner"]
```

`t` means a majority of the three nodes held the write before `kv_put()`
returned; [what a write's result means](cluster-api.md#what-a-writes-result-means)
covers `NULL` and `false`. On a follower the write is refused, naming the
leader:

```bash
q 1 "SELECT pgbully.kv_put('app/mode', 'standby')"
```

```text
ERROR:  cannot store a key: this node is not the leader
DETAIL:  Node 3 currently leads the cluster.
HINT:  Key/value writes must be issued on the leader.
```

A write is part of the caller's transaction. One that rolls back never
becomes visible anywhere:

```bash
psql -h 127.0.0.1 -p 5503 -d postgres -X <<'SQL'
BEGIN;
SELECT pgbully.kv_put('app/mode', 'maintenance');
ROLLBACK;
SQL
q 1 "SELECT pgbully.kv_get('app/mode')"                    # still active
```

Every node reports the same checksum of its rows when it is in sync:

```bash
for n in 1 2 3; do q $n "SELECT hash FROM pgbully.endpoint_hashkv"; done
```

Now let a follower miss a write. Stop node 1, write, and start it again:

```bash
pg_ctl -D "$BASE/n1" -m fast stop
q 3 "SELECT pgbully.kv_put('app/mode', 'degraded')"        # t: 2 of 3 is a majority
pg_ctl -D "$BASE/n1" -l "$BASE/n1.log" -w start
sleep 1
q 1 "SELECT pgbully.kv_get('app/mode')"                    # degraded
```

Node 1 learnt the leader's version from a heartbeat and, finding itself
behind, pulled the missing row before answering the read.
[Replication](../concepts/replication.md) explains the mechanism. What
happened to each write is listed on the leader:

```bash
q 3 "SELECT command_type, key, status, acked, needed FROM pgbully.get_command_status()"
```

## 5. The replicated log

The log holds ordered text entries, appended on the leader:

```bash
q 3 "SELECT pgbully.replicate_entry('job 42 assigned to node 2')"   # t
q 1 "SELECT pgbully.log_get_entry(1)"                                # job 42 assigned to node 2
```

`t` means a majority holds the entry and it is committed. Unlike a key/value
write, an append is **not** undone by a rollback: the leader stores each
entry in a transaction of its own, so the numbering stays dense and every
copy matches.

```bash
psql -h 127.0.0.1 -p 5503 -d postgres -X <<'SQL'
BEGIN;
SELECT pgbully.replicate_entry('job 43 assigned to node 1');
ROLLBACK;
SQL
q 2 "SELECT pgbully.log_get_entry(2)"                                # job 43 assigned to node 1
```

How far an application has consumed the log is each node's own record, kept
across restarts. On node 1, mark both entries applied and read the
counters back:

```bash
q 1 "SELECT pgbully.log_apply(2)"                                    # t
q 1 "SELECT last_index, commit_index, last_applied FROM pgbully.log_get_stats()"
```

`log_apply()` returns `false` if the entry is not yet committed on that node;
retry after a moment if the commit has not reached it yet.

## 6. Join a running cluster

A fourth server joins the running cluster. It is configured with the cluster
as it stands plus itself, and with `pgbully.initial_cluster_state =
'existing'` so that it waits to be added instead of electing itself:

```bash
initdb -D "$BASE/n4" -A trust >/dev/null
cat >> "$BASE/n4/postgresql.conf" <<EOF
port = 5504
listen_addresses = '127.0.0.1'
unix_socket_directories = '$BASE'
shared_preload_libraries = 'pgbully'
pgbully.node_id = 4
pgbully.nodes = '$NODES, 4: host=127.0.0.1 port=5504 dbname=postgres user=$USER'
pgbully.initial_cluster_state = 'existing'
pgbully.heartbeat_interval = '500ms'
pgbully.election_timeout = '3s'
EOF
pg_ctl -D "$BASE/n4" -l "$BASE/n4.log" -w start
q 4 "CREATE EXTENSION pgbully"
sleep 4
q 4 "SELECT pgbully.state(), pgbully.is_leader()"          # follower|f
grep 'joining' "$BASE/n4.log"
```

It has the highest id but stays passive, and says so in its log. Add it on
the leader:

```bash
q 3 "SELECT pgbully.add_node(4, '127.0.0.1', 5504)"        # t
sleep 3
for n in 1 2 3 4; do q $n "SELECT pgbully.leader()"; done   # 4 on every node
q 4 "SELECT pgbully.kv_get('app/mode')"                    # degraded
```

`add_node()` built the new member's connection string from the address and
port, taking `dbname` and `user` from an existing member, and pushed the new
list to everyone. Every node saved the four-member list in
`pgbully.members`; from now on `pgbully.nodes` is ignored on all of them.
Node 4 outranks node 3, so it took over, and the key/value store reached it
from the members.

The log behaves differently. A new leader fills its log from the members
before its **first append** in a term, not before a read, so node 4 has no
entries yet:

```bash
q 4 "SELECT pgbully.log_get_entry(1)"                      # (null)
q 4 "SELECT pgbully.replicate_entry('job 44 assigned to node 3')"   # t
q 4 "SELECT log_index, data FROM pgbully.log ORDER BY log_index"
```

```text
1|job 42 assigned to node 2
2|job 43 assigned to node 1
3|job 44 assigned to node 3
```

## 7. Drain a node

Turning `pgbully.enabled` off makes a node give up leadership and stop taking
part, without removing it:

```bash
q 4 "ALTER SYSTEM SET pgbully.enabled = off"
q 4 "SELECT pg_reload_conf()"
sleep 4
q 1 "SELECT pgbully.leader()"                              # 3
```

Turn it back on, and node 4 takes leadership back:

```bash
q 4 "ALTER SYSTEM RESET pgbully.enabled"
q 4 "SELECT pg_reload_conf()"
sleep 3
q 1 "SELECT pgbully.leader()"                              # 4
```

## 8. Remove a node

Remove node 1 on the leader, while node 1 is still running so that it is
told it is out:

```bash
q 4 "SELECT pgbully.remove_node(1)"                        # t
q 4 "SELECT node_id FROM pgbully.get_nodes()"              # 2, 3, 4
q 1 "SELECT pgbully.test()"
```

```text
WARNING:  pgbully: node 1 is not listed in pgbully.nodes
f
```

Node 1's worker is idle; you can stop the server. A node cannot remove
itself: to take the leader out, drain it first and remove it from the new
leader. [Cluster operations](cluster-operations.md#adding-and-removing-nodes)
covers the rules, including what to do about a node removed while it was
down.

## 9. Clean up

```bash
for n in 1 2 3 4; do pg_ctl -D "$BASE/n$n" -m fast stop; done
rm -rf "$BASE"
```

## Where next

- [Cluster operations](cluster-operations.md) for the production version of
  sections 6 to 8.
- [Replication](../concepts/replication.md) and
  [split brain](../concepts/split-brain.md) for what the store and the log
  guarantee.
- [Monitoring](../operations/monitoring.md) for what to watch.
