# Changelog

All notable changes to pgBully are documented here. The format is based on
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and this project
adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- A regression test, `t/007_api.pl`, that pins the SQL API: every function's
  signature, result, volatility, strictness and privileges, and every view's
  and table's columns, compared against `t/expected/api.out` (#17).
- The `log_status`, `command_status` and `apply_queue_status` views (#5).
- A replicated log: `replicate_entry()`, `log_append()`, `log_commit()`,
  `log_apply()`, `log_get_entry()`, `log_get_stats()`,
  `log_get_replication_status()`, `log_sync_with_leader()`,
  `get_applied_index()` and `record_applied_index()` (#7).
- `kv_put()` and `kv_delete()` hold the write on the peers before they
  return and report whether a majority has it: `true`, `NULL` when that is
  not confirmed within the new `pgbully.kv_write_timeout`, or `false` when a
  peer at a newer term rejects it.  A held row waits, invisible, in the new
  `pgbully.kv_pending` table until the leader commits or rolls back.
  `get_command_status()` gains `version`, `acked` and `needed` columns and
  follows each write to its outcome (#14).
- Cluster membership is leader-owned, versioned and persisted.
  `add_node()` and `remove_node()` run on the leader only, push the new list
  to every member and return true once a majority holds it; a member that
  was down picks the list up from the leader's heartbeats, and every node
  keeps it in `pgbully.members` in the data directory, so `pgbully.nodes`
  only seeds the initial list (#15).
- Named-member configuration: `pgbully.name` and `pgbully.initial_cluster`
  (`[id:]name=conninfo, ...`, ids by list order unless given),
  `pgbully.initial_cluster_state`, with which a new node joins a running
  cluster by waiting for the leader to add it instead of electing itself,
  `pgbully.data_dir` for pgBully's own files, and `pgbully.log_level`.
  `pgbully.node_id` and `pgbully.nodes` keep working.  The 5 s election
  timeout and 1 s heartbeat defaults stay; the configuration docs explain
  why (#16).
- The `endpoint_hashkv`, `snapshot_status` and `watch_status` views, which
  complete the etcd-style set (#6).
- `pgbully.get_command_status()` lists recent key/value writes and membership
  changes with their outcome, and `pgbully.get_apply_queue_stats()` reports on
  the rows applied from the leader (#9).
- `pgbully.kv_put_local()` and `pgbully.kv_delete_local()` change one node's
  copy of the store without replicating (#8).

### Changed
- `add_node()` and `remove_node()` raise on a follower.  `rpc_heartbeat()`
  carries the leader's membership term and version, and a member ignores
  coordinator and heartbeat messages from a node that is not in its list, so
  a removed node cannot take the cluster over (#15).

### Fixed
- After a partition heals, the key/value store and the replicated log
  converge on every node instead of keeping both sides' writes at the same
  versions and indexes.  Every row now keeps the term it was written in, and
  `rpc_kv_since()` returns it.  Once per term the leader merges the members'
  stores, taking one with a later history term as its own, through the new
  `rpc_kv_reconcile()`, and each follower then takes the leader's store;
  dropped rows are reported in the server log.  A follower takes a log entry
  only if it holds the leader's entry before it (the new `prev_term`
  argument of `rpc_log_apply()`), a different entry is replaced with
  everything after it, and only a current-term entry held by a majority is
  committed, so a minority's entry is never marked committed.  In each term
  the leader takes a member's entries where they win, a committed entry over
  an uncommitted one, otherwise the higher term (#44).
- A `kv_reset()` that rolls back no longer leaves the shared reset version
  raised, which made the leader refuse rows at or below it until a restart;
  the reset version is raised when the transaction commits (#42).
- A follower believes only the key/value version and log index advertised
  by the current leader in the current term, and forgets them when either
  changes, so a heartbeat from a deposed leader can no longer make it count
  itself complete past rows that do not exist yet, nor make every log read
  catch up for nothing (#37).
- `kv_reset()` racing other writers no longer rewinds the leader's version
  counter and hands out the same version twice; applying a reset never
  lowers a node's version or contiguous mark (#36).
- A key/value or log read on a follower whose transaction rolls back no
  longer leaves the follower permanently behind.  A read now catches up in
  a transaction of its own, over a loopback connection, where it can;
  where it pulls in the reader's transaction instead, as in `REPEATABLE
  READ` or with `kv_sync()`, the rows count as held only once that
  transaction commits (#35).
- `get_command_status()` no longer returns a key or message cut in the
  middle of a multibyte character (#43).
- A commit that wrote many keys no longer waits once per row for every
  unreachable peer.  The commit sends each peer its rows in batches, stops
  contacting a peer after a failed call, and leaves the remaining batches
  to catch-up once `pgbully.kv_write_timeout` has passed or the session is
  asked to cancel; `kv_put()` and `kv_delete()` stop offering a
  transaction's writes to a peer they could not connect to (#39).
- Key/value writes no longer lock the single `pgbully.kv_state` row until
  they commit.  Concurrent `kv_put()` calls on the leader no longer wait
  for one another, and an idle transaction on a follower that caught up no
  longer blocks the leader's pushes.  Only `kv_reset()`, `kv_compact()` and
  `kv_delete_local()` raise the high-water mark, the highest version of the
  rows they remove; a follower's contiguous mark is persisted only when no
  other transaction holds the row (#40).
- A node removed while it was down can no longer come back as a second
  leader whose writes are applied.  `rpc_kv_apply()`, `rpc_kv_stage()`,
  `rpc_kv_discard()`, `rpc_log_apply()` and `rpc_membership_apply()` take
  the sender's id in a new `sender_id` argument and refuse a sender that is
  not a member.  `rpc_coordinator()` carries the sender's membership term
  and version, like `rpc_heartbeat()`, and a heartbeat or coordinator
  message from a non-member whose membership is older than the receiver's
  is answered with a higher term, so the sender steps down, pulls the newer
  membership and goes idle.  The worker drops leadership whenever this node
  is not a member (#34).
- `rpc_heartbeat()` no longer does outbound work while the leader waits for
  its answer.  It only records what it learned: this node's worker brings
  the membership into line with the leader's, and a background worker
  offers a lagging leader the key/value rows it lacks, one offer at a time
  per node, checking for interrupts and stopping at the first failed call.
  A slow follower can no longer stall heartbeats to the other members (#38).
- `add_node()` and `remove_node()` always raise when this node turns out
  not to be the leader as the change is installed.  They used to re-check,
  and could go on to install the list without holding the shared-memory
  lock if the leadership had come back in between (#41).
- A new leader takes the newest membership list any reachable member holds
  before it builds a change, so a change it missed is no longer undone
  (#33).
- The leader no longer advertises a key/value version whose transaction is
  still open, so a follower that catches up meanwhile cannot mark itself
  complete past a row it could not yet see (#32).
- `kv_sync()` pulls from the leader at once, as documented, instead of
  waiting for a heartbeat to advertise the leader's newer version (#30).
- The election term is kept in `pgbully.term` in the data directory, so a
  restarted leader no longer comes back behind its followers and has its
  pushes ignored until it wins again (#29).
- `kv_put()`, `kv_delete()` and `kv_reset()` push to the peers when the
  leader's transaction commits instead of before; a rolled-back write no
  longer reaches the followers, and `PREPARE TRANSACTION` is refused after
  a key/value write (#22).
- A follower that missed a `kv_reset()` now receives it when it catches up,
  and can no longer push the rows the reset dropped back into the leader
  (#24).
- A follower that lost a push no longer keeps the hole once a later push
  arrives; it tracks the highest version below which it holds every row and
  catches up from there (#21).
- `kv_reset()` no longer lets a restarted leader reissue versions it had
  already used; a new `pgbully.kv_state` table keeps the highest version seen
  (#23).
- The first key/value read on a lagging follower now sees the rows it just
  pulled from the leader; it used to answer from before the catch-up (#26).
- A follower that is behind no longer fails key/value reads in a read-only
  transaction; it answers from its local copy (#27).
- A non-participating higher-id node (disabled, or not a member) no longer
  blocks every election, and a leader that went silent is no longer reported
  once the election timeout fires (#25).
- A `postgresql://` URI in `pgbully.nodes` no longer leaves the peer
  unreachable (#28).
- `pgbully.kv_get()` and `pgbully.kv_list_keys()` no longer return memory
  freed by `SPI_finish()`; on an assert-enabled server they returned an empty
  string (#19).
- `pgbully.add_node()`, `remove_node()`, `set_debug()`, `kv_get()` and
  `kv_exists()` are `STRICT`. `add_node()` with a `NULL` address crashed the
  backend (#11).
- The functions reporting leadership, term, state and version are
  `VOLATILE`; as `STABLE` a long query could keep seeing a leader that had
  already changed (#12).

### Changed
- `get_apply_queue_stats()` reports `queue_capacity`, `retry_index` and
  `retry_attempts` as NULL, since pgBully has no apply queue and retries
  nothing (#5).
- `EXECUTE` is revoked from `PUBLIC` on every function and granted back on
  the read-only ones only. `is_leader()`, `kv_get()`, `kv_exists()`,
  `kv_list_keys()` and `kv_get_stats()` were reachable through the default
  grant rather than a deliberate one (#13).
- `pgbully.kv_get_stats()` is declared `RETURNS TABLE`, returning its one row
  as a set (#10).

## [1.0.0] - 2026-06-03

Initial release.

### Added
- Bully leader-election algorithm implemented as a per-node background worker.
- Term-based extension to the classic algorithm: monotonic epoch that fences
  out stale leaders and triggers voluntary step-down.
- Automatic failover to the highest-id surviving node, and reclaim by a
  recovered higher-id node ("the bully returns").
- libpq-based peer transport (messages delivered as `pgbully.rpc_*` SQL calls)
  with cached connections, connect/statement timeouts, and TCP keepalives.
- GUCs: `pgbully.node_id`, `pgbully.nodes`, `pgbully.heartbeat_interval`,
  `pgbully.election_timeout`, `pgbully.connect_timeout`, `pgbully.enabled`.
- Monitoring/control SQL surface: `node_id()`, `leader()`, `is_leader()`,
  `state()`, `term()`, `status()`, `peers()`, the `cluster` view, and
  `force_election()`.
- Cluster-manager API: the vendor-neutral function and view set a control
  plane expects from any consensus backend, so an application written against
  that interface runs on pgBully unchanged. Functions are unqualified
  (`pgbully.get_cluster_status()`, `pgbully.get_nodes()`, `pgbully.is_leader()`,
  `pgbully.get_leader()`, `pgbully.get_term()`, `pgbully.init()`,
  `pgbully.add_node()`, `pgbully.remove_node()`, `pgbully.get_worker_state()`,
  `pgbully.get_version()`, `pgbully.test()`, `pgbully.set_debug()`,
  `pgbully.get_queue_status()`, `pgbully.get_nodes_json()`); the etcd-style
  views (`pgbully.member_list`, `pgbully.endpoint_status`, ...) live in the
  `pgbully` schema, alongside `pgbully.cluster_state`,
  `pgbully.cluster_overview`, `pgbully.worker_status` and `pgbully.nodes`.
- `pgbully.add_node()` / `pgbully.remove_node()` change membership in shared
  memory at once; `pgbully.nodes` stays the source of truth and a reload
  restores it.
- `pgbully.set_debug()` and per-iteration worker state logging.
- Replicated key/value store: `pgbully.kv_put()`, `kv_get()`, `kv_delete()`,
  `kv_exists()`, `kv_list_keys()`, `kv_get_stats()`, `kv_compact()`,
  `kv_reset()` and `kv_sync()`, over the `pgbully.kv` table, with the
  `pgbully.kv_status` and `pgbully.kv_store_status` views. Writes are accepted
  only on the leader, stamped with the current term and a monotonic version,
  and pushed to every reachable peer; reads are local. A node that was down
  catches up in both directions — it pulls what it missed, and pushes what a
  leader that won on node id alone is missing. Not a quorum store: a partition
  can strand recent writes on the losing side.
- The log-replication half of the interface is deliberately absent rather than
  declared-and-raising: without a quorum there is nothing to put behind it.
- Support for PostgreSQL 15, 16, 17 and 18.
- TAP regression suites (`t/001_bully.pl` for election and failover,
  `t/002_cluster_api.pl` for the cluster-manager API) and a dependency-free
  shell integration test (`test/integration.sh`).
- Full documentation set under `docs/`.

[Unreleased]: https://github.com/pgElephant/pgbully/compare/v1.0.0...HEAD
[1.0.0]: https://github.com/pgElephant/pgbully/releases/tag/v1.0.0
