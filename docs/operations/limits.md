# Limits

What pgBully does on failure, and where its guarantees stop. Read this
before relying on it for correctness.

## Failover behavior

| Event | Result |
|---|---|
| The leader's server or host dies | the followers time out after `election_timeout`; the highest remaining id becomes leader |
| The old leader returns | it runs an election as soon as its worker starts and, having the higher id, takes leadership back |
| A network blip shorter than `election_timeout` | no election; heartbeats resume |
| A follower dies | no election; the leader marks it unreachable, and writes that still reach a majority keep returning `true` |
| The leader is drained (`pgbully.enabled = off`) | it gives up leadership at once; the next-highest id takes over within an election timeout |
| A network partition | each side without a leader elects one; see [split brain](../concepts/split-brain.md) |

The time to a new leader is about `election_timeout` plus the time to
contact the higher-id members, each of which can cost up to the connect
timeout if it does not answer; see
[tuning the timeouts](../user-guide/configuration.md#tuning-the-timeouts).

## Consistency

pgBully's election is timeout-based, not a quorum consensus protocol.

- **Leadership is advisory.** pgBully reports the election result. It does
  not block writes on other nodes, route connections, promote replicas or
  move data. Acting on `pgbully.is_leader()` is your application's job.
- **A partition can produce two leaders.** Each side may elect its own, and
  both report `is_leader() = true` until the partition heals and the term
  resolves it. See [split brain](../concepts/split-brain.md), including how
  to fence.
- **The key/value store and the log are not consensus stores.** Leadership is
  decided by id, not by who holds the most data. A write can be lost with
  the leader that committed it, and after a partition the side with the
  newer term keeps its key/value writes, whether or not it held a majority;
  see [split brain](../concepts/split-brain.md#what-happens-to-the-data),
  [what the key/value store guarantees](../concepts/replication.md#what-the-keyvalue-store-guarantees)
  and [what the log guarantees](../concepts/replication.md#what-the-log-guarantees).
- **Reads are local.** They may be stale by up to a heartbeat, and in a
  read-only transaction, or for a role that cannot write the tables, a
  follower does not catch up before answering.
- **No synchronized clocks needed, but pauses matter.** pgBully measures
  elapsed time locally and never compares clocks between nodes. A node that
  stalls for longer than `election_timeout` (a frozen VM, a long I/O stall)
  can still trigger an election, or keep believing it leads after the others
  have moved on.

## Known limits

- **A node removed while it was down** still holds the old membership when it
  returns, and may elect itself before it learns otherwise. The members
  refuse it and tell it to step down, and it goes idle once it has their
  newer list; until then it may briefly report itself as leader. Set
  `pgbully.enabled = off` on it, or delete its `pgbully.members`, before
  starting it again to avoid even that. See
  [cluster operations](../user-guide/cluster-operations.md#adding-and-removing-nodes).
- **The leader cannot remove itself.** Drain it first, then remove it on the
  new leader.
- **`add_node()` builds a minimal connection string**: `host`, `port`, and
  the `dbname` and `user` of an existing member. Other options must come from
  the server's environment or a password or service file.
- **`PREPARE TRANSACTION` is refused** in a transaction that has written to
  the key/value store, because nothing would push the writes at `COMMIT
  PREPARED`.
- **Log appends are not transactional.** An entry is stored the moment it is
  appended and stays if the calling transaction rolls back.
- **A new leader fills its log on its first append,** not on a read: until
  it appends, it does not show entries it lacks.
- **`kv_compact()` runs on the leader only.** Followers keep their
  tombstones, and a member that has not caught up past the compacted version
  never learns of those deletions. Compact while every member is up.
- **Peer reachability is accurate only on the leader.** A follower's
  `pgbully.peers()` and `pgbully.member_list` can show other followers as
  reachable or not according to when it last heard from them.
- **`pgbully.get_command_status()` is in memory,** per node, holds the last
  128 commands, and is emptied by a restart.
- **Membership size and format.** At most 64 members; each connection string
  at most 511 bytes and free of commas; in `postgresql.conf` the whole list
  must be on one line, since a quoted value cannot span lines.
- **The worker does not run on a server in recovery,** so a physical standby
  cannot be a member.
- **Platforms.** pgBully builds against PostgreSQL 15 to 18 on Linux and
  macOS. It uses POSIX `poll()` and does not build on Windows.
- **`pgbully.nodes` is two things:** the membership setting and a view.
  `SHOW pgbully.nodes` reads the setting; `SELECT * FROM pgbully.nodes`
  reads the view.
