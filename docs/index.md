# pgBully documentation

pgBully is a PostgreSQL extension that elects one leader among a set of
PostgreSQL servers with the Bully algorithm. Each server runs a background
worker that talks to the others over libpq, on the normal PostgreSQL port.
The reachable node with the highest id leads; when it fails, the next highest
takes over, and when it returns, it takes leadership back.

On top of the election, pgBully provides three things that every node can
read locally:

- a **replicated key/value store**, written on the leader and copied to every
  member;
- a **replicated log** of ordered text entries, owned by the leader;
- **leader-owned membership**: nodes are added and removed on the leader, and
  the list is saved on every node.

It also implements the vendor-neutral cluster-manager interface
(`pgbully.get_cluster_status()`, `pgbully.member_list` and the rest), so a
control plane written against that interface runs on pgBully unchanged.

pgBully supports PostgreSQL 15, 16, 17 and 18 on Linux and macOS.

## Mental model

A cluster is a list of members, each an id and a libpq connection string.
Every node holds the same list and knows which entry is itself. The leader
sends a heartbeat to every member at a fixed interval. A follower that hears
nothing for `pgbully.election_timeout` starts an election: it contacts every
member with a higher id. If any answers, it waits for that node to win. If
none answers, it declares itself leader, increments the **term**, and tells
everyone. Because the highest reachable id always wins, the outcome is
deterministic.

The term is a counter that grows with every new leader and is saved on disk.
A message stamped with an older term is ignored, and a leader that hears of a
newer term steps down. That is how stale leaders are fenced out, including
after a network partition heals.

The key/value store and the log ride on the same leader and term: the leader
numbers every write, pushes it to the members, and a member that missed
something pulls it from the leader. They are not consensus stores, because
the Bully algorithm elects by id, not by who holds the most data. The
[replication](concepts/replication.md) and
[split brain](concepts/split-brain.md) pages explain what that means in
practice.

pgBully reports who leads. It does not route connections, promote replicas
or fence writes; acting on leadership is up to your application.

## Map of the documentation

| Section | Read it to |
|---|---|
| [Getting started](getting-started/index.md) | Install pgBully and bring up a three-node cluster |
| [User guide](user-guide/index.md) | Configure a cluster, follow the hands-on tutorial, change membership, and look up every SQL function, view and setting |
| [Concepts](concepts/index.md) | Understand the Bully algorithm, the architecture, how replication works, and what happens in a partition |
| [Operations](operations/index.md) | Monitor a cluster, deploy it well, know its limits, and fix problems |
| [Development](development/index.md) | Build, package and test pgBully, and contribute changes |

## Terms used in these docs

- **Node id**: the integer that identifies a member. Higher ids win
  elections.
- **Term**: the leadership epoch, incremented each time a node becomes
  leader.
- **Leader, follower, candidate, waiting**: the four worker states; see
  [worker states](concepts/bully-algorithm.md#worker-states).
- **Majority**: more than half of the configured members, whether they are up
  or not.
