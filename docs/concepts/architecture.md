# Architecture

pgBully is a single shared library with no processes or listeners of its
own beyond one PostgreSQL background worker. Its parts are the election
worker, a shared-memory control block, SQL functions that peers call over
libpq, a libpq transport, and, on top of those, the key/value store, the
replicated log and the membership code.

```text
   +------------------------------ one PostgreSQL node ------------------------------+
   |                                                                                 |
   |   +--------------------+        shared memory         +-----------------------+ |
   |   |  election worker   |<-------- PgbShared --------->| backends              | |
   |   |  (background)      |  state, term, leader, peers, | rpc_* from peers,     | |
   |   |                    |  versions, flags, counters   | your SQL sessions     | |
   |   +---------+----------+                              +-----------+-----------+ |
   |             | libpq (outbound)                      SQL over libpq | inbound    |
   +-------------+------------------------------------------------------+------------+
                 |                                                      |
                 v  election, coordinator, heartbeat, membership        |
        +------------------+                                  +------------------+
        |   peer node B    |                                  |   peer node C    |
        +------------------+                                  +------------------+
```

## The election worker

`src/worker.c`. One worker runs per node, registered from `_PG_init()` and
started once recovery has finished, so it does not run on a server in
recovery (a physical standby). It needs no database connection: all local
state is in shared memory and all peer traffic is outbound libpq. Its loop:

1. handles a configuration reload, re-reading the membership and dropping
   cached connections;
2. brings the membership into line with the leader's when a heartbeat has
   found the two differ, pulling the leader's list or handing it ours;
3. stands down if `pgbully.enabled` is off, stays passive if the node is
   still waiting to join a running cluster, and drops any leadership and
   stays idle if the node is not a member;
4. snapshots the shared state and acts on its role:
    - **leader**: sends a heartbeat to every member each
      `heartbeat_interval`, and steps down if a member answers a heartbeat,
      or the coordinator announcement that follows an election, with a
      higher term; it then pulls that member's membership, in case it was
      removed;
    - **follower** or **waiting**: starts an election once
      `election_timeout` has passed without hearing from a leader;
    - **candidate**: runs the election;
5. sleeps on its latch until the next deadline, or until a backend wakes it.

PostgreSQL restarts the worker 5 seconds after a crash; it rebuilds its view
from shared memory, the saved term and membership, and the peers.

## Shared memory

`src/shmem.c`, with the layout in `struct PgbShared` in `include/pgbully.h`.
One fixed-size block, requested through `shmem_request_hook` (the reason
pgBully needs PostgreSQL 15 or newer) and protected by one LWLock. It holds:

- the node's state, term and known leader, and the election timers;
- the membership (up to 64 members) with each member's reachability, and
  the membership term and version;
- the key/value version and the replicated log's last index on this node,
  and the leader's, as advertised on heartbeats;
- flags that backends raise for the worker, such as `election_requested`,
  and the worker's latch;
- the monitoring counters and the ring of the last 128 commands that
  `pgbully.get_command_status()` reads.

The worker and every backend attach to the same block. At startup the term
is loaded from `pgbully.term`.

## RPC handlers

`src/rpc.c` for the election messages, `src/kv.c`, `src/log.c` and
`src/membership.c` for the rest. A message between nodes is not a bespoke
protocol but an ordinary SQL function call, run by a normal backend on the
receiving node:

| Message | Function | Effect on the receiver |
|---|---|---|
| ping | `rpc_ping()` | returns its id |
| election | `rpc_election(from)` | if it outranks the sender and takes part, schedules its own election and returns its id |
| coordinator | `rpc_coordinator(id, term, ...)` | adopts the leader and term if the term is not older and the sender is a member; tells a removed sender to step down |
| heartbeat | `rpc_heartbeat(id, term, ...)` | refreshes the leader timer, records the leader's versions, and asks the worker to bring the membership into line in either direction; tells a removed sender to step down |

The key/value, log and membership handlers are listed in
[SQL functions](../user-guide/sql-functions.md#rpc-handlers). Each handler
updates shared memory under the lock and sets the worker's latch. Reusing SQL
over libpq means peer traffic uses PostgreSQL's own authentication, TLS and
`pg_hba.conf` rules.

A handler also records that the sender is alive. The worker learns of
liveness only by calling peers, and a follower calls nobody in steady state;
without this, a follower would report the leader whose heartbeats it is
receiving as unreachable.

A heartbeat handler does no outbound work of its own. The leader's worker
calls its members one at a time and waits for each answer, so a handler that
pulled a membership list, or pushed rows, before answering would hold up the
heartbeats to every other member. It records what it learned and returns;
the worker reconciles the membership, and the rows for a leader that is
behind are offered by a short-lived background worker, `pgbully key/value
offer`, one at a time per node. That worker needs a free
`max_worker_processes` slot; if none is free, the next heartbeat tries again.

## Transport

`src/transport.c`. The worker keeps one cached libpq connection per member,
reconnects lazily after a failure, and drops all connections on a reload or
a membership change. Each connection is opened with libpq's
`connect_timeout` and TCP keepalives, and runs with a `statement_timeout`,
all derived from
[`pgbully.connect_timeout`](../user-guide/configuration.md#pgbullyconnect_timeout),
so a dead or hung peer cannot stall the worker for long. A failed call marks
the member unreachable for that round.

The worker calls members one at a time. Key/value writes are different: the
backend running `kv_put()` or `kv_delete()` sends the write to every member
in parallel and waits for a majority, using its own connections.

## Key/value store, log and membership

`src/kv.c`, `src/log.c` and `src/membership.c`. All three are built on the
one thing the Bully algorithm provides, an agreed leader with a monotonic
term: the leader numbers every change, pushes it to the members, and a member
that missed something pulls it from the leader. The key/value rows and the
log live in ordinary tables in the extension's schema, written by the
backends that call the functions and by the `rpc_*` handlers; the worker only
advertises the versions on its heartbeats. Membership lives in shared memory
and in the `pgbully.members` file. [Replication](replication.md) explains the
mechanisms and their guarantees.

## Cluster-manager interface

`src/cluster_api.c` and `src/commands.c` project the same state through the
vendor-neutral interface (`pgbully.get_cluster_status()`, `pgbully.get_nodes()`,
the etcd-style views). It is a projection, not a second source of truth.
Two details are translated on the way out: a member's `address` and `port`
are recovered from its conninfo through libpq, and the internal `waiting`
state is reported as `candidate`.

## Configuration

`src/config.c` defines the GUCs and parses `pgbully.nodes` and
`pgbully.initial_cluster`, both in GUC check hooks (to reject a malformed
value) and when the worker loads the membership at startup and on reload. A
saved `pgbully.members` file takes precedence over both.

## Files on disk

Besides its tables, pgBully keeps two files in the data directory, or in
[`pgbully.data_dir`](../user-guide/configuration.md#pgbullydata_dir):

| File | Contents |
|---|---|
| `pgbully.term` | the highest term this node has seen |
| `pgbully.members` | the membership this node holds, with its term and version, once it has been changed at runtime or received from a leader |

Both are written with a durable rename. A physical copy of the data
directory (`pg_basebackup`, a file-system snapshot) carries them along; see
[backups](../operations/best-practices.md#backups) for what that means when
restoring or cloning a node.

## Why this shape

- **No external dependencies.** pgBully needs only what PostgreSQL provides;
  there is no etcd, ZooKeeper or Consul to run.
- **No second listener.** Peer traffic uses the PostgreSQL port and its
  authentication, so there is nothing extra to secure.
- **Crash-friendly.** The worker is restarted automatically and holds no
  state that is not in shared memory or on disk.

## An election, step by step

```text
follower F                         higher member H
   |  (election_timeout passes with no heartbeat)
   |--- rpc_election(F) ----------->|   H is alive and takes part
   |<-------------- H's id ---------|   F defers to it: WAITING
   |                                |--- H runs its own election ---> ...
   |<-- rpc_coordinator(H, term) ---|   the winner announces itself
   |   F follows H: FOLLOWER        |
```

If no higher member answers, F becomes leader: it increments the term,
saves it, and sends `rpc_coordinator()` to every member.
