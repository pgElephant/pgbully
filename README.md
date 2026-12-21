<div align="center">

# pgBully

**Leader election, a replicated key/value store and a replicated log, inside PostgreSQL.**

[![CI](https://github.com/pgElephant/pgbully/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/pgElephant/pgbully/actions/workflows/ci.yml?query=branch%3Amain)
[![PostgreSQL 15–18](https://img.shields.io/badge/PostgreSQL-15%20%7C%2016%20%7C%2017%20%7C%2018-336791)](https://www.postgresql.org/)
[![License](https://img.shields.io/badge/license-PostgreSQL-blue.svg)](LICENSE)

</div>

## Overview

pgBully is a PostgreSQL extension that turns a set of independent servers
into a cluster with one elected leader. A background worker on every node
exchanges heartbeats with its peers over libpq and runs the Bully election
algorithm: the reachable node with the highest id becomes leader, and when it
fails the next highest takes over. No external coordinator is needed.

| Feature | Description |
|---|---|
| Leader election | Bully algorithm with a persisted, monotonic term |
| Key/value store | Leader-ordered writes, replicated to every node, with majority acknowledgement |
| Replicated log | Append-only entries, committed once a majority stores them |
| Membership | Add and remove nodes at runtime; join a running cluster by name |
| Monitoring | Status functions and views for the cluster, store, log and command queue |
| Footprint | Runs as a background worker; depends only on libpq |

## Supported platforms

| | |
|---|---|
| PostgreSQL | 15, 16, 17, 18 |
| Operating systems | Linux (Ubuntu 22.04/24.04, EL 8/9), macOS |
| Architectures | amd64, arm64 |

## Installation

> `main` is the development line for pgBully 2.0 and is not released. For
> production use the [1.0 release](https://github.com/pgElephant/pgbully/releases/tag/v1.0)
> or the `V1_STABLE` branch.

<details open>
<summary><b>From source</b></summary>

```bash
git clone https://github.com/pgElephant/pgbully.git
cd pgbully
make PG_CONFIG=/path/to/pg_config
sudo make install PG_CONFIG=/path/to/pg_config
```

Requires the PostgreSQL server development headers and a C compiler.
</details>

<details>
<summary><b>Packages</b></summary>

CI builds packages for every supported PostgreSQL version:

- DEB: `postgresql-<PG>-pgbully` (Ubuntu 22.04, 24.04)
- RPM: `pgbully_<PG>` (EL 8, EL 9)
</details>

## Configuration

pgBully must be preloaded. Give every node the same member list and its own
id in `postgresql.conf`:

```ini
shared_preload_libraries = 'pgbully'

pgbully.node_id = 1
pgbully.nodes   = '1:host=10.0.0.1 port=5432 dbname=postgres, 2:host=10.0.0.2 port=5432 dbname=postgres, 3:host=10.0.0.3 port=5432 dbname=postgres'
```

The value must stay on one line: PostgreSQL refuses to start if a setting
spans several lines.

Nodes can also be named instead of numbered:

```ini
pgbully.name                  = 'db1'
pgbully.initial_cluster       = 'db1=host=10.0.0.1 port=5432 dbname=postgres, db2=host=10.0.0.2 port=5432 dbname=postgres, db3=host=10.0.0.3 port=5432 dbname=postgres'
pgbully.initial_cluster_state = 'new'      # 'existing' to join a running cluster
```

| Setting | Default | Purpose |
|---|---|---|
| `pgbully.heartbeat_interval` | `1s` | How often the leader sends heartbeats |
| `pgbully.election_timeout` | `5s` | Silence after which followers start an election |
| `pgbully.connect_timeout` | `2s` | Timeout for each peer connection |
| `pgbully.kv_write_timeout` | `5000ms` | How long a write waits for a majority |
| `pgbully.data_dir` | data directory | Where the term and member list are kept |

Restart the server, then run `CREATE EXTENSION pgbully;` on each node. The
[configuration guide](docs/user-guide/configuration.md) covers every setting.

## Quick start

```sql
-- Which node leads?
SELECT node_id, state, is_leader, leader_id, term FROM pgbully.status();

-- Every member and whether it is reachable
SELECT * FROM pgbully.cluster;
```

```
 node_id | is_self | is_leader | reachable |           last_seen           | conninfo
---------+---------+-----------+-----------+-------------------------------+----------
       1 | t       | f         | t         |                               | host=10.0.0.1 ...
       2 | f       | f         | t         | 2026-12-21 10:15:02.113+00    | host=10.0.0.2 ...
       3 | f       | t         | t         | 2026-12-21 10:15:02.410+00    | host=10.0.0.3 ...
```

Stop node 3 and node 2 is leader within `election_timeout`. Start node 3 again
and it takes leadership back.

## Usage

### Key/value store

Writes are accepted only on the leader (a follower raises an error naming
it). Each write is numbered, held by the peers, and made visible everywhere
when its transaction commits. Reads are served locally.

```sql
SELECT pgbully.kv_put('config/primary', '10.0.0.3');
SELECT pgbully.kv_get('config/primary');
SELECT pgbully.kv_delete('config/primary');
```

`kv_put()` and `kv_delete()` return `true` when a majority holds the write,
`NULL` when the write is stored on the leader but a majority did not confirm
it within `kv_write_timeout`, and `false` when nothing was written: this node
was no longer leader, or (for `kv_delete()`) the key did not exist.

### Replicated log

```sql
SELECT pgbully.replicate_entry('{"event": "failover", "to": 2}');
SELECT pgbully.log_get_entry(1);
SELECT * FROM pgbully.log_status;
```

### Membership

```sql
SELECT pgbully.add_node(4, '10.0.0.4', 5432);   -- run on the leader
SELECT pgbully.remove_node(4);
```

A new node started with `initial_cluster_state = 'existing'` fetches the
current member list from the cluster instead of using its own configuration.

## How it works

```
   node 1 (follower)          node 2 (follower)          node 3 (LEADER)
  ┌──────────────────┐       ┌──────────────────┐       ┌──────────────────┐
  │ background worker│◀─────▶│ background worker│◀─────▶│ background worker│
  │  kv · log · term │       │  kv · log · term │       │  kv · log · term │
  └──────────────────┘       └──────────────────┘       └──────────────────┘
           ▲                    heartbeats, elections, kv/log pushes  │
           └──────────────────────── SQL RPCs over libpq ─────────────┘
```

Each node runs a background worker that calls `pgbully.rpc_*` functions on its
peers. A follower that hears nothing for `election_timeout` sends an election
message to every higher node. If none answers, it declares itself leader with
a higher term. The leader's heartbeat carries its term and the latest store,
log and member versions, so followers that fell behind catch up. See
[architecture](docs/concepts/architecture.md) and
[the Bully algorithm](docs/concepts/bully-algorithm.md).

## Guarantees and limitations

- pgBully is not a consensus protocol. During a network partition each side
  can elect its own leader. When the partition heals, the higher term wins and
  the other leader steps down. See [split brain](docs/concepts/split-brain.md).
- Election is deterministic: the highest reachable id always wins, so a
  restarted high-id node takes leadership back.
- The store is not a quorum store. A write that returned `NULL` may still be
  lost if the leader fails before a majority stores it, and a partition can
  strand recent writes on the side that loses the election.
- Store and log writes are pushed when the transaction commits. A rolled-back
  transaction pushes nothing. `PREPARE TRANSACTION` is refused.

The [limits page](docs/operations/limits.md) lists the rest.

## Production deployment

- Run an odd number of nodes, at least three, so a majority exists after a
  single failure.
- Use the same `pgbully.nodes` or `initial_cluster` on every node.
- The role in each conninfo must be able to connect to the peer, execute the
  `pgbully.rpc_*` functions and write the `pgbully` key/value and log tables.
  Each node's own entry must be reachable from the node itself.
- Keep `election_timeout` above `heartbeat_interval` plus
  `max(2s, connect_timeout)`, with margin for each member that may be down.
  See [best practices](docs/operations/best-practices.md).
- Watch `pgbully.status()` and the [monitoring views](docs/operations/monitoring.md).

## Troubleshooting

<details>
<summary><b>Every node says it is leader</b></summary>

The nodes cannot reach each other. Check `reachable` in `pgbully.cluster`,
then test each conninfo with `psql` from the other nodes.
</details>

<details>
<summary><b><code>kv_put()</code> returns NULL</b></summary>

The leader could not reach a majority within `kv_write_timeout`. Check that
more than half the nodes are up and reachable.
</details>

<details>
<summary><b>The worker does not start</b></summary>

`pgbully` must be in `shared_preload_libraries`, and that setting needs a
server restart. Check the server log for lines tagged `pgbully`.
</details>

More in [troubleshooting](docs/operations/troubleshooting.md).

## Documentation

The documentation is published at
<https://pgelephant.github.io/pgbully/>.

| | |
|---|---|
| [Getting started](docs/getting-started/index.md) | Installation and a first cluster |
| [User guide](docs/user-guide/index.md) | Configuration, operations, SQL reference |
| [Concepts](docs/concepts/index.md) | Algorithm, architecture, replication, split brain |
| [Operations](docs/operations/index.md) | Monitoring, best practices, limits, FAQ |
| [Development](docs/development/index.md) | Building, testing, contributing |

## Contributing

Bug reports and pull requests are welcome on
[GitHub](https://github.com/pgElephant/pgbully/issues). Run `make installcheck`
before you submit a change. See [contributing](docs/development/contributing.md).

## License

PostgreSQL License. Copyright (c) 2026, pgEdge, Inc. See [LICENSE](LICENSE).
