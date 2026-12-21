# Changelog

All notable changes to pgBully are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project
adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

Development toward 2.0 on `main`. Version 1.0 is maintained on `V1_STABLE`.

### Added
- An upgrade path from 1.0: `ALTER EXTENSION pgbully UPDATE TO '2.0'`, with
  the 1.0 install script kept so that 1.0 can still be installed.
  `t/013_upgrade.pl` checks that an upgraded install matches a fresh one and
  that a running cluster can be upgraded one node at a time (#62).

## [1.0] - 2026-12-21

Initial release.

### Leader election
- The Bully algorithm runs in a background worker on every node: the
  reachable node with the highest id leads, the next highest takes over when
  it fails, and a recovered higher node takes leadership back.
- A monotonic term, persisted across restarts, fences out stale leaders. A
  leader that sees a higher term steps down.
- Peers talk over libpq by calling `pgbully.rpc_*` functions, with cached
  connections, connect and statement timeouts and TCP keepalives. Each call
  names its sender, and peers that predate an argument are called without it.

### Key/value store
- `kv_put()`, `kv_get()`, `kv_delete()`, `kv_exists()`, `kv_list_keys()`,
  `kv_get_stats()`, `kv_compact()`, `kv_reset()`, `kv_sync()`,
  `kv_put_local()` and `kv_delete_local()`, over the `pgbully.kv` table.
- Writes are accepted only on the leader and numbered with a version it owns.
  `kv_put()` and `kv_delete()` wait up to `pgbully.kv_write_timeout` for a
  majority to hold the write and return `true`, `NULL` when that is not
  confirmed, or `false` when nothing was written.
- Writes are pushed to the peers when the transaction commits, in batches,
  skipping a peer that failed and bounded by a deadline. A rolled-back write
  is never visible on any peer.
- A node that fell behind catches up from the current leader, in a
  transaction of its own, and a node that is ahead hands its rows to the
  leader. After a partition heals the stores converge: the side with the
  higher term wins.

### Replicated log
- `replicate_entry()`, `log_append()`, `log_commit()`, `log_apply()`,
  `log_get_entry()`, `log_get_stats()`, `log_get_replication_status()`,
  `log_sync_with_leader()`, `get_applied_index()` and
  `record_applied_index()`.
- An entry is committed once a majority stores it. Followers accept an entry
  only after the entry before it, conflicting entries are replaced by the
  leader's, and only entries of the current term are committed by counting,
  so an entry that only a minority held is never committed.

### Membership
- `add_node()` and `remove_node()` run on the leader, push the new list to
  every member and return true once a majority holds it. The list is
  versioned, persisted in `pgbully.members` and picked up by members that were
  down.
- Members can be named with `pgbully.name` and `pgbully.initial_cluster`; a new
  node with `pgbully.initial_cluster_state = 'existing'` fetches the list from
  the running cluster.
- A node removed while it was down cannot lead or write when it returns.

### SQL interface
- Native functions `node_id()`, `leader()`, `is_leader()`, `state()`,
  `term()`, `status()`, `peers()`, `force_election()` and the `cluster` view.
- The cluster-manager API: `get_cluster_status()`, `get_nodes()`,
  `get_leader()`, `get_term()`, `get_command_status()`,
  `get_apply_queue_stats()` and related functions, with the `member_list`,
  `endpoint_status`, `endpoint_hashkv`, `cluster_state`, `log_status`,
  `command_status`, `apply_queue_status` and other views.
- Functions that change state are not granted to PUBLIC; read-only functions
  and views are. Functions that take arguments are STRICT, except `kv_put()`
  and `kv_delete()`, and functions that report cluster state are VOLATILE.

### Configuration
- `pgbully.node_id`, `pgbully.nodes`, `pgbully.name`,
  `pgbully.initial_cluster`, `pgbully.initial_cluster_state`,
  `pgbully.heartbeat_interval`, `pgbully.election_timeout`,
  `pgbully.connect_timeout`, `pgbully.kv_write_timeout`, `pgbully.enabled`,
  `pgbully.data_dir` and `pgbully.log_level`.

### Platforms and packaging
- PostgreSQL 15, 16, 17 and 18 on Linux and macOS.
- DEB packages for Ubuntu 22.04 and 24.04 and RPM packages for EL 8 and 9, on
  amd64 and arm64.

### Testing and documentation
- TAP suites for election, the cluster-manager API, key/value replication,
  membership, the log, named members, unreachable peers, locking, removed
  nodes, catch-up and partitions, and a test that pins the SQL API.
- Documentation under `docs/`: getting started, user guide, concepts,
  operations and development.

### Known limitations
- Election is not consensus: during a partition each side can elect a
  leader. The higher term wins when the partition heals.
- After a partition heals, the key/value store keeps the higher-term side's
  writes, not the majority's. See `docs/concepts/split-brain.md`.
- Reads are local and can be stale by up to one heartbeat.
- No Windows support, and the worker does not run on a standby in recovery.

[Unreleased]: https://github.com/pgElephant/pgbully/compare/v1.0...HEAD
[1.0]: https://github.com/pgElephant/pgbully/releases/tag/v1.0
