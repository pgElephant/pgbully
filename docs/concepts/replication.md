# Replication

The key/value store and the replicated log are built on the one thing the
Bully algorithm provides: a single agreed leader with a term that only grows.
Neither is a consensus store. This page explains how each replicates and
what each guarantees; the function reference is in the
[cluster-manager API](../user-guide/cluster-api.md).

The common pattern is:

- **The leader numbers every change.** Only the leader accepts writes, and it
  gives each one the next number from a counter it owns, together with the
  term it was written under.
- **The leader pushes changes** to every member it can reach.
- **A member that missed something pulls it.** The leader advertises how far
  it has got on every heartbeat; a member that finds itself behind fetches
  what it is missing from the leader.
- **The term fences out old leaders.** A member refuses changes stamped with
  a term older than its own.

What neither does is influence the election. The Bully algorithm elects the
highest reachable id, not the node with the most data, so the guarantees
below hold while one leader is in charge, and weaken when leadership changes
or the network partitions. [Split brain](split-brain.md) covers the
partition case.

## The key/value store

### Leader numbering

`kv_put()` and `kv_delete()` run only on the leader; on a follower they raise
an error that names the leader, rather than forwarding the write. Each write
takes the next **version** from a counter in shared memory and is stamped
with the current **term**. After a restart the counter starts again from
the highest version in `pgbully.kv` or in `pgbully.kv_state.high_water`,
whichever is greater. `kv_reset()`, `kv_compact()` and `kv_delete_local()`
record there the highest version of the rows they remove, so the counter
never reuses a number. Ordinary writes do not touch `pgbully.kv_state`, so
concurrent writers on the leader do not wait for one another there. A
deletion is stored as a tombstone row so that it replicates like any other
write.

A member applies a row only if its term is at least the member's own and its
version is higher than the version the member holds for that key, or the
same version written at a higher term. A deposed leader's late writes are
therefore dropped on arrival. Every row keeps the term it was written in,
however it reaches a member, which is what lets the store be reconciled
after a partition; see [new leaders](#new-leaders).

### Majority hold

A write is part of the caller's transaction, and the leader does not know
whether that transaction will commit when `kv_put()` returns. So before
returning, the leader sends the row to every member in parallel with
`rpc_kv_stage()`, and each member **holds** it: stores it in
`pgbully.kv_pending`, where no read sees it. The call returns:

- `true` as soon as a majority of the members, the leader included, holds
  the row;
- `NULL` if no majority confirms within
  [`pgbully.kv_write_timeout`](../user-guide/configuration.md#pgbullykv_write_timeout);
- `false` if a member answers with a newer term, which means this node no
  longer leads; nothing is written.

A majority is counted over the configured members, reachable or not. A
member that the leader cannot connect to while holding one write is not
offered the transaction's later writes, so a transaction that writes many
keys waits out a connection attempt to a dead member once, not once per
write.

### Push at commit

When the transaction commits, the backend that wrote the row pushes it to
every reachable member with `rpc_kv_apply()` before the commit returns, and
that makes it visible there. When the transaction rolls back, whole or to a
savepoint, the members are told to drop the held row with
`rpc_kv_discard()`. A rolled-back write is therefore never visible anywhere
but inside the leader's own transaction. An unreachable member does not fail
the write; it catches up later.

The client waits for the push, and cannot cancel it, because it runs after
the transaction has ended. So the push is bounded, whatever the number of
writes:

- each member gets the rows in batches of up to 100 per call, rather than a
  call per row;
- a member that the transaction could not reach while holding its writes,
  or whose call fails during the push, is not contacted again;
- every member gets its first batch, and the later batches stop once the
  push has taken longer than `pgbully.kv_write_timeout` (at least
  `pgbully.connect_timeout`), or once the session is asked to cancel or
  terminate.

A row that does not reach a member this way is pulled by that member when
it next catches up, and its command shows `proposed` until then.

`PREPARE TRANSACTION` is refused in a transaction that has written to the
store, because nothing would push the rows at `COMMIT PREPARED`.

### Pending rows

A held row is settled by the leader's commit push or rollback message. If
that message is lost (the leader crashed, the network dropped it), the
member settles the row the next time it catches up from the leader: a write
the leader committed, or has overwritten since, is taken from the leader's
table, and one the leader does not have is dropped once it can no longer
belong to an open transaction there, that is, once it is older than the
member's `pgbully.kv_write_timeout` or comes from an older term. A newer
write of the same key, or a reset, also settles it.

A new leader does not promote rows it holds pending: it cannot know whether
the old leader committed them.

### Catch-up

The leader advertises its version on every heartbeat. It advertises only
versions whose transactions have ended: while a transaction that took
version *v* is still open, the leader advertises at most *v* - 1, because
that row is not yet visible to fetch.

A member measures how far behind it is from its **contiguous mark**, the
highest version below which it holds every row (`pgbully.kv_state.synced`),
not from the highest version it holds. So a push that was lost is still
pulled after later pushes arrived. The mark survives a restart. It is
persisted without waiting: a push or catch-up that finds the
`pgbully.kv_state` row held by another open transaction leaves the mark to
a later one, so an idle transaction that caught up never blocks the
leader's pushes. A mark persisted a little behind only makes a restarted
member fetch a few rows again.

A member that is behind pulls the missing rows from the leader with
`rpc_kv_since()`:

- before answering `kv_get()`, `kv_exists()` or `kv_list_keys()`;
- when `kv_sync()` is called.

The pull writes to the tables, so it is skipped in a read-only transaction
and for a role without write access to them; the read then answers from the
local copy.

A read normally pulls in a transaction of its own, over a loopback
connection to the member's own `pgbully.nodes` address, so the rows it
pulls are committed whatever becomes of the reader's transaction, and the
reader holds no locks on them. A read in a `REPEATABLE READ` or
`SERIALIZABLE` transaction, or in one that has already written, would not
see rows committed that way, or could wait for itself, so it pulls inside
the reader's transaction instead, as `kv_sync()` always does. Those rows
count as held only once that transaction commits: a rollback, or a
rollback to a savepoint, takes them away and leaves the member behind, and
the next read pulls them again.

A member believes only what the current leader advertises in the current
term. A deposed leader that has not noticed yet may advertise versions the
new leader never wrote; after a new leader or term, a member waits for that
leader's own heartbeat. It counts itself complete up to what the leader it
pulled from had advertised, plus whatever the answer shows without a gap,
and no further.

### New leaders

Because the highest id wins, a node that was down while the cluster kept
writing can come back and lead with an older store. A member that sees from
the heartbeat that the leader is **behind** it pushes the rows the leader is
missing, stamped with the current term so that the leader accepts them. It
does so from a background worker it starts for the purpose, not in the
heartbeat call, so the leader's heartbeats to the other members do not wait
for it. A
node that was down therefore heals in both directions.

The same worker also reconciles the store, once per term, before the member
takes anything else from a new leader. It asks the leader to reconcile with
`rpc_kv_reconcile()`: the leader fetches the stores of the members it can
reach, and if one of them holds a later history than its own (a higher
term among its rows), takes that store as its own, dropping its rows that the store lacks. The member then fetches the
leader's whole store and takes it as its own in the same way. A leader
also reconciles before its own first write in a term, since that write
alone would make its store the latest. After a
partition, that is what makes every node hold the same rows; see
[split brain](split-brain.md#the-keyvalue-store).

### Resets

`kv_reset()` empties the store on the leader and every reachable member, and
takes a version of its own, so it is replicated like a write: a member that
missed it receives it first when it next catches up (`rpc_kv_since()` sends
it as a row with an empty key) and drops its rows before taking newer ones.
Every node remembers the version of the last reset it applied
(`pgbully.kv_state.reset_version`) and refuses any row older than that, so a
member that has not caught up yet cannot push the dropped rows back. A
member that holds less than the reset's version is raised to it, but no
node ever lowers its version: on the leader, a reset that waits for other
writers' row locks must not hand out again the versions they took
meanwhile. A reset takes effect when its transaction commits; one that rolls
back leaves no reset behind, and nothing is refused on its account.

### What the key/value store guarantees

While one leader is in charge:

- writes are accepted only on the leader, so you always know which node took
  your data;
- a row is visible only after the writing transaction commits, and never if
  it rolls back;
- `true` means a majority held the row before the call returned;
- every member that is up and connected sees every committed write, in
  version order per key, within about a heartbeat of reading.

What it does **not** guarantee:

- **That a write survives the leader.** A committed write reaches the
  members that were reachable at commit. If the leader then fails, a member
  that missed the push can only get it from the old leader, when that node
  returns. If the old leader's data is lost, so is the write, whatever
  `kv_put()` returned.
- **That the write is visible on a majority when `kv_put()` returns.** It is
  visible once the transaction commits and the push reaches the members;
  `pgbully.get_command_status()` shows whether that push reached a majority
  (`applied`) or not (`proposed`).
- **Linearizable reads.** Reads are local and may be stale by up to a
  heartbeat, majority or not.
- **Consistency through a partition.** Each side may elect a leader. The
  side without a majority returns `NULL` (or `false`) for every write, but a
  write that returned `NULL` still commits locally if its transaction does.
  When the partition heals, the side whose rows carry the newer term wins,
  whether or not it held a majority, and the other side's writes from the
  partition are dropped. See
  [split brain](split-brain.md#the-keyvalue-store).

Use the store for cluster-scoped configuration that every node should be
able to read locally, not for data you cannot afford to lose.

## The replicated log

### Leader numbering

`replicate_entry()` and `log_append()` run only on the leader. Appends are
serialized; each entry takes the next index, densely from 1, and records the
term it was written in. The leader stores the entry in a transaction of its
own, over a loopback connection to its own membership entry, before it sends
it anywhere. An append therefore takes effect at once and is not undone if
the calling transaction rolls back, like `nextval()`. That is what keeps the
indexes dense and every copy identical to the leader's.

### Push and commit

The appending backend then pushes the entry to every reachable member with
`rpc_log_apply()`. A member refuses an entry from a sender whose term is
older than its own, so a deposed leader cannot write through it, and from a
sender that is not a member, so a removed node cannot either. A member
takes an entry only if it already holds the leader's entry just before it,
so every member that takes an entry holds the leader's log up to it. Where
it holds a different entry at the same index, the leader's replaces it, and
the entries after it are dropped, unless the member's entry is committed
and the leader's is not. A member that refuses an entry because it lacks
the one before it is sent the entries it lacks.

An entry is **committed** once a majority of the members, the leader
included, holds it; `replicate_entry()` returns `true` then, or `NULL` if a
majority did not confirm it, in which case the entry stays stored and may be
committed later. As in Raft, only an entry of the leader's current term is
committed by counting; one that `log_append()` writes under an older term is
committed with the next current-term entry. Members learn the leader's
commit index with every entry pushed to them and on every catch-up.

### Catch-up

The leader advertises its last index on every heartbeat. A member that is
behind, measured from the highest index below which it holds every entry,
pulls what it is missing with `rpc_log_since()` before answering
`log_get_entry()`, or at once with `log_sync_with_leader()`. As with the
store, the pull is skipped in a read-only transaction or for a role that
cannot write `pgbully.log`, the pull runs in a transaction of its own where
it can, otherwise in the reader's, whose commit the entries then wait for,
and only the index the current leader advertises in the current term is
believed.

### New leaders

In each term, before it sends a member anything, the leader compares that
member's log with its own from its commit index on. At the first index where
they differ, a committed entry wins over one that is not, and otherwise the
entry written at the higher term wins; if the member's wins, its entries
from there on replace the leader's. Where the leader has no entry, the
member's fills the gap. Without that, a node that was down while entries
were committed could win the election on its id and overwrite them. The
comparison happens on the first append, or at once with
`log_sync_with_leader()` on the leader, not on a read: until then,
`log_get_entry()` on the new leader does not show entries it lacks.

Once per term a follower also checks its log against the leader's before a
read, even when it does not look behind, and drops entries past the
leader's last one that are not committed and come from an earlier term.

### The applied index

How far the application has consumed the log is each node's own record,
kept in `pgbully.log_state`, part of the caller's transaction, and preserved
across restarts. `log_apply()` refuses an entry that is not committed on
that node, since an uncommitted entry may still be replaced.

### What the log guarantees

While one leader is in charge, every member sees the same entries in the
same order, and a committed entry is held by a majority. Leadership is still
decided by id, not by who holds the most entries, so a partition can elect a
leader on each side. When it heals, the logs are brought back into line: an
entry a majority committed is kept, and entries only a minority held may be
replaced; see [split brain](split-brain.md#the-replicated-log). Treat the
log as an
ordered event stream that survives the loss of a minority of members while
the network is whole, not as a consensus log.

## Membership

Membership changes use the same pattern, with a (term, version) pair in
place of a single counter: the leader numbers each new list, pushes it to
the members of the old and new lists, and confirms it once a majority of the
new list holds it; a member with an older list pulls the leader's, and one
with a newer list hands it to the leader. A list made under a newer term
always wins over one made under an older term. Every node saves the list it
holds in `pgbully.members`. See
[cluster operations](../user-guide/cluster-operations.md#adding-and-removing-nodes).
