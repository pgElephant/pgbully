# FAQ

### Does every PostgreSQL node need the extension installed?

Yes. pgBully has no central coordinator. Every member must load `pgbully`
through `shared_preload_libraries`, have a unique id, hold the same
membership list, and have `CREATE EXTENSION pgbully` run in the database its
peers connect to. A node missing any of these looks unreachable to the
others. See [installation](../getting-started/installation.md#checklist-for-every-node).

### How do nodes talk to each other?

Over libpq, on the normal PostgreSQL port. Every message is a SQL function
call (`pgbully.rpc_heartbeat()`, `pgbully.rpc_election()` and the others
listed in [RPC handlers](../user-guide/sql-functions.md#rpc-handlers)) run on
the receiving node. Peer traffic therefore uses your existing
authentication, TLS and `pg_hba.conf` rules; there is no separate listener.

### Which node becomes the leader?

The reachable node with the highest id. Give the highest id to the node you
want leading in normal operation.

### What happens when the leader fails?

The followers stop hearing heartbeats. After `pgbully.election_timeout`, the
highest surviving id wins an election and announces itself. See
[failover behavior](limits.md#failover-behavior).

### What happens when the failed leader comes back?

It runs an election as soon as its worker starts and, having the higher id,
takes leadership back. That is the defining behavior of the Bully algorithm;
pgBully does not offer a "sticky" leader that is not preempted. To keep a
returning node from leading, start it with `pgbully.enabled = off`.

### Is this Raft or Paxos? Is it safe against split brain?

No. It is the Bully election algorithm, which does not use majority voting.
During a network partition each side can elect its own leader; the term
makes the stale leader step down once the network heals. If two leaders at
once would be unsafe for your workload, fence leader-only actions. See
[split brain](../concepts/split-brain.md).

### Can I use it from something that expects a generic consensus backend?

Yes. pgBully implements the vendor-neutral cluster-manager interface
(`pgbully.get_cluster_status()`, `pgbully.get_nodes()`,
`pgbully.member_list` and the rest), so an application written against it
runs on pgBully unchanged. See the
[cluster-manager API](../user-guide/cluster-api.md).

### Does it have a key/value store?

Yes, with weaker guarantees than a consensus store. Writes are accepted only
on the leader and replicated to every member; reads are local on any node;
`kv_put()` reports whether a majority held the write. Because the election
does not consider who holds which writes, a write can be lost with its
leader, and after a partition the side with the newer term keeps its writes
and the other side's are dropped. Good for
cluster-scoped configuration, wrong for anything you cannot lose. See
[replication](../concepts/replication.md#the-keyvalue-store).

### Does it replicate a log?

Yes, with the same caveat. `replicate_entry()` keeps an ordered,
leader-owned log whose entries are committed once a majority holds them. But
leadership is decided by id, not by who holds the most entries. After a
partition the logs are brought back into line, a committed entry winning
over one that is not, but an entry that was never committed may be
replaced. See
[replication](../concepts/replication.md#the-replicated-log).

### Does pgBully move data, promote replicas, or fence writes?

No. It elects a leader and tells you who it is, through
`pgbully.is_leader()` and `pgbully.leader()`. Acting on that (promotion,
routing, fencing, running a singleton job) is up to your application or
tooling. See
[using leadership in an application](../user-guide/cluster-operations.md#using-leadership-in-an-application).

### Does it require synchronized clocks?

No. It measures elapsed time locally and never compares clocks across nodes.

### How many nodes are supported?

Up to 64. Three or five suit most deployments; see
[best practices](best-practices.md#size-the-cluster).

### Can I add or remove a node without editing every node's configuration?

Yes. Run `pgbully.add_node()` or `pgbully.remove_node()` on the leader; the
change is pushed to every member and saved. A new node can join a running
cluster with `pgbully.initial_cluster_state = 'existing'`. See
[cluster operations](../user-guide/cluster-operations.md).

### Can I take a node out of elections without removing it?

Yes: set `pgbully.enabled = off` and reload. See
[draining a node](../user-guide/cluster-operations.md#draining-a-node).

### Do I need to restart to change configuration?

Only for `shared_preload_libraries`, `pgbully.node_id`, `pgbully.name`,
`pgbully.initial_cluster_state` and `pgbully.data_dir`. The other settings
take effect on reload. See
[applying changes](../user-guide/configuration.md#applying-changes).

### Which PostgreSQL versions and platforms are supported?

PostgreSQL 15, 16, 17 and 18, on Linux and macOS. Earlier PostgreSQL
versions lack the `shmem_request_hook` pgBully relies on; Windows is not
supported. See [limits](limits.md#known-limits).

### How do I try it locally?

Follow the [tutorial](../user-guide/tutorial.md), or run the bundled
integration test, which starts three throwaway servers and checks election,
failover and the bully's return:

```bash
PG_CONFIG=/path/to/pg_config ./test/integration.sh
```

See [testing](../development/testing.md) for the full test suite.

### What is a term?

A number that grows by one each time a node becomes leader and is saved on
every node. It lets nodes ignore messages from a deposed leader and lets a
superseded leader notice it must step down. See
[the term extension](../concepts/bully-algorithm.md#the-term-extension).
