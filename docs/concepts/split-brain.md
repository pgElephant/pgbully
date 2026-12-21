# Split brain

A split brain is two nodes acting as leader at the same time. pgBully's
election is timeout-based and does not require a majority, so a network
partition can produce one. This page explains how it happens, how pgBully
resolves it when the partition heals, what happens to data written in the
meantime, and how to protect your application.

## How a partition elects two leaders

Take a three-node cluster led by node 3, and a partition that separates node
3 from nodes 1 and 2:

1. Node 3 keeps sending heartbeats. They fail, but nothing tells a leader to
   step down except a reply carrying a newer term, so node 3 **remains
   leader** of a side that contains only itself.
2. Nodes 1 and 2 hear nothing for `pgbully.election_timeout` and hold an
   election. Node 2 finds no higher node reachable, becomes leader, and
   increments the term.
3. Both node 3 and node 2 now report `pgbully.is_leader() = true`, node 3 at
   the old term and node 2 at the new one.

The same happens whichever side the old leader ends up on: every side that
cannot hear a leader elects the highest id it can reach. A side need not be
a majority to elect a leader, so in a partition into several pieces each
piece can have one.

## How terms resolve it

The term is the leadership epoch. It is incremented by every new leader and
written through to `pgbully.term` in each node's data directory (or
`pgbully.data_dir`) whenever it changes, so a restart never takes a node back
to an older term. When the partition heals:

1. Node 3 sends its next heartbeat to node 2, which answers with its own,
   higher term. Node 3 sees a newer term in the reply and **steps down**,
   adopting that term.
2. Node 2's heartbeat reaches node 3, which now accepts it. But node 2 has a
   lower id than node 3, and a node that hears from a lower-id leader starts
   an election to take over.
3. Node 3 wins that election at a new, higher term and announces itself.
   Nodes 1 and 2 accept the announcement because its term is the newest they
   have seen.

The cluster converges on one leader, the highest reachable id, within about
one heartbeat round and one election. Between the heal and that election, a
leader with an older term is refused everywhere: members drop coordinator
messages and key/value or log pushes stamped with a term older than their
own.

If both sides happened to elect leaders at the same term, the same mechanism
applies: the lower-id leader's heartbeat makes the higher-id one hold an
election at a higher term.

## What happens to the data

During the partition each side keeps working:

- On the side **without** a majority, `kv_put()` and `kv_delete()` return
  `NULL` (no majority confirmed the write within
  `pgbully.kv_write_timeout`), and `replicate_entry()` returns `NULL`. The
  writes are still stored there: a key/value write commits on that leader if
  its transaction commits, and a log entry is stored at once.
- On the side **with** a majority, writes return `true` and log entries are
  committed as usual.

When the partition heals, the new leader reconciles the two histories, and
every node ends up with the same key/value rows and the same log.

### The key/value store

Both leaders numbered their writes from the same counter value, so the two
sides hold different rows under the same versions. Each row records the term
it was written in, and that tells the two histories apart:

- A node's **history term** is the highest term of the rows it holds. Of
  two histories, the one with the higher history
  term is the later leader's, and **wins**. At the same version, the row
  written at the higher term wins.
- In each new term, every follower first asks the leader to reconcile
  (`rpc_kv_reconcile()`). The leader fetches the stores of the members it
  can reach. If one has a later history than its own, the leader **takes
  that store as its own**: it drops its rows that the store does not hold at
  the same version or later, and takes the store's rows. It also takes any
  newer rows from members with the same history.
- The follower then fetches the leader's whole store and takes it as its own
  in the same way. Until it has done so in the current term, it takes
  nothing else from the leader. Followers do this from a background worker
  that a heartbeat starts, and before a read or `kv_sync()`. A leader also
  reconciles before its own first write in a term: that write alone would
  give its store the newest term.
- Rows written in the current term are never dropped, since only the current
  leader writes them. A leader that takes another store bumps its version;
  followers that had already checked their store in this term see that
  version when they next catch up, and check again.

Every row dropped is reported in the server log:

```text
LOG:  pgbully: taking the store of node 1, written up to term 4, over this node's, written up to term 3
LOG:  pgbully: dropped key "only3" at version 3, term 3, which node 1 does not hold
```

In the three-node example, node 3 wrote at term 1 and nodes 1 and 2 at term
2. After the heal, node 3 leads at term 3 and takes the store of node 1 or
2: node 3's own rows from the partition are dropped, and every node holds
the rows written on the `{1, 2}` side.

The history term decides, not which side held a majority. A node that is cut
off alone elects itself at a newer term than the majority's leader; if your
application writes to it there, its writes win after the heal and the
majority's writes from the same time are dropped, although `kv_put()`
returned `NULL` on it and `true` on the majority. Fence leader-only writes as
described below if that matters to you.

### The replicated log

The log follows the same rules as Raft's, apart from how the leader is
chosen:

- A member takes an entry only if it already holds the leader's entry just
  before it. Where it holds a different entry at the same index, the
  leader's replaces it and everything after it is dropped. So a member that
  takes an entry holds the same log as the leader up to that entry.
- An entry is **committed** only when a majority holds it, and only an entry
  of the leader's current term is committed by counting the members that
  hold it; an earlier entry is committed with it. A minority's entry is
  never marked committed.
- Before it pushes anything to a member in a new term, the leader compares
  the member's log with its own from its commit index on. At the first index
  where they differ, the entry that wins replaces the other and the entries
  after it follow: a **committed entry wins over one that is not**, and
  otherwise the entry written at the **higher term** wins. A member that
  cannot be reached is compared when it can, before it is sent anything.
- A member that refuses an entry because it lacks the one before it is sent
  the entries it lacks. Once per term, a follower also checks its log
  against the leader's before a read or `log_sync_with_leader()`, and drops
  entries past the leader's last one that are not committed and come from an
  earlier term.

So the committed entry from the `{1, 2}` side wins at index 2 over node 3's
term-1 entry. In the other direction, an entry that a node cut off alone
wrote at a newer term loses to the entry the majority committed at the same
index, because a committed entry wins. Replaced entries are reported in the
server log:

```text
LOG:  pgbully: replaced log entry 2 of term 3 and every entry after it with the leader's entry of term 4
```

A committed entry is never replaced by one that is not committed, so an
application that applies only committed entries (`log_apply()` refuses any
other) does not see an applied entry change.

### Detecting divergence

Reconciliation happens within a heartbeat or two of the new leader's first
heartbeat. To check it, compare the nodes:

```sql
-- on every node; equal hashes mean equal live key/value rows
SELECT endpoint, hash FROM pgbully.endpoint_hashkv;

-- on every node; compare entry by entry
SELECT log_index, term, data, committed FROM pgbully.log ORDER BY log_index;
```

`kv_sync()` and `log_sync_with_leader()` on a follower, and
`log_sync_with_leader()` on the leader, run the steps above at once.

## Fencing in your application

pgBully reports the election result; it does not stop a node that believes
it leads from acting. If two leaders acting at once would corrupt your data,
add a fence:

- **Require a majority before acting.** On the would-be leader, check that a
  majority of members is reachable before doing leader-only work, and stop
  when it is not. A `kv_put()` that returns `true` is one such check: it
  proves a majority held a write moments ago. A node on the minority side
  gets `NULL` instead.
- **Carry the term with every action.** Record `pgbully.term()` when you act
  as leader, store it with the effect (a row, a lock, a request header), and
  have the target reject an action whose term is lower than the highest it
  has seen. This is the same fencing token pgBully uses internally.
- **Use an external fence** where the resource supports one: a lease in a
  quorum store, storage-level fencing, or a lock held on a shared database.
- **Keep timeouts sane.** A long VM pause or a congested network can look
  like a partition. Tune the timeouts as described in
  [configuration](../user-guide/configuration.md#tuning-the-timeouts).

For many uses, such as a scheduled job that is safe to run twice, a short
overlap is harmless and no fence is needed. [Limits](../operations/limits.md)
lists the other cases where pgBully's guarantees stop.
