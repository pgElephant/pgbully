# Testing

pgBully is a multi-node extension, so single-backend `pg_regress` tests
cannot exercise it. It has two test suites instead: TAP tests that start
real clusters with `PostgreSQL::Test::Cluster`, and a dependency-free shell
script.

## The TAP suites

```bash
make installcheck PG_CONFIG=/path/to/pg_config
```

`make installcheck` runs every file in `t/` against the installed
extension, so run `make install` first. It needs PostgreSQL built or
packaged with its TAP test modules (`--enable-tap-tests` for a source build,
the `postgresql-server-dev-NN` package on Debian and Ubuntu) and the
`IPC::Run` Perl module (`libipc-run-perl` on Debian and Ubuntu). Logs of a
failed run are in `tmp_check/log/`.

| Suite | Covers |
|---|---|
| `t/001_bully.pl` | Three nodes: the highest id wins the first election, failover when the leader is killed, the restarted leader taking leadership back, a higher node with `pgbully.enabled = off` not blocking the election, and exactly one leader at a time |
| `t/002_cluster_api.pl` | The cluster-manager interface on two nodes, one described by a `postgresql://` URI: agreement with the native functions, address and port recovered from each conninfo, every view selectable with the expected columns, `add_node()` and `remove_node()` on the leader, `NULL` arguments, volatility, exactly the read-only functions granted to `PUBLIC`, the key/value store (refusal on a follower, term fencing, reset, local writes), `get_command_status()` and `get_apply_queue_stats()`, a returning leader taking back writes made while it was down, and failover seen through the interface |
| `t/003_kv_replication.pl` | The key/value store when pushes go missing (made to fail by renaming `rpc_kv_apply()` on a follower): reads while behind, including in a read-only transaction; catch-up from the contiguous mark; resets that survive restarts and are pulled by a follower that missed them; `kv_sync()`; writes reaching peers only on commit, never on rollback or rollback to a savepoint; `PREPARE TRANSACTION` refused; `endpoint_hashkv`; the majority result of `kv_put()` and `kv_delete()` and the pending rows behind it; versions of open transactions not advertised; a heartbeat not waiting for the rows offered to a lagging leader |
| `t/004_membership.pl` | Leader-owned membership on four nodes: a non-member cannot take over, changes refused on a follower, a change reaching every member, a member that was down catching up, the list surviving restarts and reloads, a removed node staying out, a change short of a majority still spreading, and a new leader building on the newest list |
| `t/005_log.pl` | The replicated log on three nodes: leader-only appends reaching every follower committed, appends surviving the caller's rollback, catch-up after a lost push or a restart, the applied index surviving a restart, an entry without a majority stored but not committed, and a new leader taking the entries it lacks |
| `t/006_initial_cluster.pl` | `pgbully.name` and `pgbully.initial_cluster` with ids by position, a fourth node joining with `initial_cluster_state = 'existing'` and syncing once added, `pgbully.data_dir` relative and absolute, `pgbully.log_level`, and invalid settings refused |
| `t/007_api.pl` | The SQL API on one node: every function's signature, result, volatility, strictness and privileges, and every view's and table's columns, compared with `t/expected/api.out` |
| `t/008_kv_unreachable_peer.pl` | Commits with a peer that accepts connections and never answers: the push is batched, skips the peer after its first failure and is bounded by `pgbully.kv_write_timeout`, and what it skips is caught up later |
| `t/009_kv_state_locks.pl` | Key/value writers that do not wait for each other on `pgbully.kv_state`, a follower that applies pushes while an idle transaction has read from it, and the marks surviving a restart |
| `t/010_removed_node.pl` | A node removed while it was down coming back: it is told to step down, learns it is out and goes idle, never leads again, and its key/value writes are not applied; the data and membership handlers refusing a sender that is not a member, and heartbeat and coordinator messages from one answered with a higher term |
| `t/011_catch_up.pl` | The marks that say how far a node has caught up, on two nodes: a key/value or log read, or `kv_sync()`, whose transaction or savepoint rolls back, whether it pulls in a transaction of its own or in the reader's, after which the follower still holds the rows; `kv_reset()` racing other writers without handing out a version twice; a heartbeat from an older term not believed; a rolled-back `kv_reset()` leaving no reset behind |
| `t/012_partition.pl` | Writes on both sides of a partition, made by pointing each side's `pgbully.nodes` at a dead port: after the heal every node holds the higher-term side's key/value rows, and the committed log entries, also when a node cut off alone ran ahead in term; a minority's log entry is never marked committed |
| `t/013_upgrade.pl` | Upgrading from 1.0: an install upgraded with `ALTER EXTENSION` has the API of `t/expected/api.out` and the same extension members and dumped tables as a fresh one; a three-node 1.0 cluster upgraded one node at a time, the leader included, keeps electing and replicating and loses nothing |

Several suites make an RPC fail deterministically by renaming the handler
on one node with `ALTER FUNCTION ... RENAME TO` for a moment, rather than
relying on timing; follow that pattern in new tests.

## The integration test

```bash
PG_CONFIG=/path/to/pg_config ./test/integration.sh
```

`test/integration.sh` needs nothing but PostgreSQL and the installed
extension. It creates three throwaway servers under `$TMPDIR` on ports from
`BASE_PORT` (default 55431), and checks with `psql` that the highest id wins,
that the next takes over when the leader is stopped, that the leader takes
leadership back when it returns, and that exactly one node leads. It removes
the servers when it exits. The package workflow also runs it against every
installed package.

## Continuous integration

`.github/workflows/ci.yml` runs on every push to `main` and every pull
request:

| Job | Does |
|---|---|
| Lint | `git diff --check` for whitespace errors in every tracked file, `actionlint` on the workflows, and `shellcheck` on every shell script |
| PostgreSQL 15, 16, 17, 18 | on Ubuntu 24.04 with PGDG packages: build with `COPT=-Werror`, install, run `test/integration.sh`, then `make installcheck`; logs are uploaded on failure |
| macOS | build and install against Homebrew's PostgreSQL 18 and run `test/integration.sh` |
| Packages | `packages.yml` for one combination: PostgreSQL 18, Ubuntu 24.04 and Enterprise Linux 9, amd64 |

The documentation is built separately by `docs.yml`; see
[building](building.md#workflows).

## Before you submit

1. `make COPT=-Werror` with no warnings, against at least one supported
   PostgreSQL version.
2. `make install`, then `test/integration.sh` and `make installcheck`.
3. A test for the change, in the suite that covers that area.
4. If you changed `docs/`, `mkdocs build --strict`.
