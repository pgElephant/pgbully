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

When the partition heals, pgBully does **not** reconcile the two histories:

- **Key/value store.** Both leaders numbered their writes from the same
  counter value, so the two sides can hold different rows under the same
  versions. After the heal, every node compares only version numbers, sees
  nothing to fetch, and keeps what it has: the new leader keeps the rows
  written on its side, and members that were on the other side keep theirs.
  Writes one side made beyond the versions the other side reached are
  exchanged normally. The result can be a store that differs between nodes,
  key by key, until each affected key is written again.
- **Replicated log.** Both leaders appended at the same indexes. A member
  that holds an entry at an index keeps the one with the higher term, and a
  new leader fills only the indexes it lacks, so after the heal the leader
  and the members can hold different entries at the same index, and an entry
  the minority side could not commit can end up committed on the leader.

In both cases the outcome depends on which node leads after the heal (the
highest id), not on which side had the majority. This was observed with a
three-node cluster partitioned into `{3}` and `{1, 2}`: after the heal, node
3 led with its own key/value rows and log entry, and nodes 1 and 2 kept the
ones written on their side.

### Detecting and repairing divergence

After a partition, compare the nodes:

```sql
-- on every node; equal hashes mean equal live key/value rows
SELECT endpoint, hash FROM pgbully.endpoint_hashkv;

-- on every node; compare entry by entry
SELECT log_index, term, data FROM pgbully.log ORDER BY log_index;
```

To repair the key/value store, write the correct value of each affected key
again on the leader (a new write takes a new version and replaces the key
everywhere), or, if the store can be rebuilt, call `pgbully.kv_reset()` and
write it afresh. pgBully has no function to rewrite log entries already
held; an application that cannot tolerate a divergent log should not use the
replicated log across partitions.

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
