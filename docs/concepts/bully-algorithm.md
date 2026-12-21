# The Bully algorithm

pgBully implements the leader-election algorithm introduced by Hector
Garcia-Molina in *"Elections in a Distributed Computing System"* (IEEE
Transactions on Computers, 1982), with a small, practical extension: a
monotonic **term** that protects it against messages from stale leaders.

## The textbook algorithm

Every process has a unique numeric id. The **highest-id live process is always
the coordinator (leader)**. The algorithm defines three messages:

- **ELECTION** — sent to processes with a *higher* id to ask "are you there?".
- **ANSWER / OK** — the reply that says "yes, I'll take over, stand down".
- **COORDINATOR** — broadcast by the winner to announce it is now leader.

When a process `P` notices the leader is gone (or it just started up):

1. `P` sends **ELECTION** to every process with a higher id.
2. If **nobody answers**, `P` wins: it becomes coordinator and sends
   **COORDINATOR** to all lower-id processes.
3. If **someone answers**, `P` gives up the election and waits for a
   **COORDINATOR** message. (If none arrives within a timeout, it restarts the
   election.)

When a process receives an **ELECTION** from a lower id, it returns **OK** and
starts its own election. The recursion drives the election "up" to the highest
live id, which wins. A recovering high-id process re-runs the election and
*bullies* the incumbent out of leadership — hence the name.

## How pgBully maps onto it

| Textbook concept | pgBully implementation |
|---|---|
| Process id | `pgbully.node_id` |
| ELECTION message | `pgbully.rpc_election(from)` over libpq |
| OK / ANSWER | `rpc_election()` returning the peer's id; a peer that is not taking part (disabled, or still joining) returns `NULL` and is not waited for |
| COORDINATOR message | `pgbully.rpc_coordinator(id, term)` |
| "leader is gone" detection | `election_timeout` elapses with no `HEARTBEAT` |
| recovering process re-elects | worker raises `election_requested` on startup |

pgBully adds a periodic **HEARTBEAT** (`rpc_heartbeat`) so followers can detect
a dead leader by silence rather than by probing, and so a returning higher-id
node is noticed quickly.

### Worker states

| From | Event | To |
|---|---|---|
| FOLLOWER | `election_timeout` passes without a heartbeat, or the worker starts | CANDIDATE |
| CANDIDATE | no higher id answers | LEADER |
| CANDIDATE | a higher id answers | WAITING |
| WAITING | a coordinator message or heartbeat arrives from the winner | FOLLOWER |
| WAITING | no winner announces itself within `election_timeout` | CANDIDATE |
| LEADER | a heartbeat reply carries a higher term | FOLLOWER |
| any | a coordinator message or heartbeat with a newer term | FOLLOWER |
| any but CANDIDATE | a lower id starts an election, or leads | CANDIDATE |

- **FOLLOWER** — following a known leader, or waiting for one to appear.
- **CANDIDATE** — actively probing higher-id peers right now.
- **WAITING** — probed higher peers, at least one is alive, expecting it to
  win; re-runs the election if no coordinator arrives within
  `election_timeout`.
- **LEADER** — this node is the coordinator and is sending heartbeats.

## The term extension

The textbook algorithm assumes reliable messaging and no stale state. In a
real cluster, a deposed leader can come back and send an outdated COORDINATOR,
or two partitions can briefly each elect a leader. pgBully attaches a
monotonically increasing **term** to leadership:

- A node becoming leader **increments** the term and stamps its COORDINATOR and
  HEARTBEAT messages with it. Every node writes the highest term it has seen
  to `pgbully.term` in its data directory (or `pgbully.data_dir`) each time
  it changes, so a restarted node never goes back to an older term.
- A COORDINATOR/HEARTBEAT is **accepted only if its term ≥ the receiver's
  term**; older announcements are ignored.
- Every HEARTBEAT reply carries the receiver's current term. If a leader sees a
  **higher** term in a reply, it knows a newer leader exists and **steps down**.

This means a stale leader emerging from a partition is harmless: its term is
behind, its messages are rejected, and its own heartbeat replies tell it to
resign. [Split brain](split-brain.md) walks through a partition and its
healing step by step.

pgBully also refuses leadership claims from nodes outside the membership: a
COORDINATOR from a non-member is dropped, and so is a HEARTBEAT unless it
carries a newer membership list than the receiver's. If the receiver's list
is newer than the sender's, the sender has been removed, and either message
is answered with a term above the sender's, so the sender steps down; it then
pulls the receiver's membership, finds itself left out, and stops taking
part. The
members also refuse key/value, log and membership calls from a non-member,
whatever term it claims. A node removed while it was down therefore cannot
take the cluster over when it returns.

## The bully reasserts itself

pgBully is faithful to the algorithm's defining property — the highest live id
*always* leads:

- On startup or restart, a node raises `election_requested` and runs an
  election immediately.
- A follower that receives a COORDINATOR or HEARTBEAT from a **lower-id** leader
  raises `election_requested` to take over.

So when a higher-id node returns from the dead, it reclaims leadership within
about one election cycle, exactly as Garcia-Molina described.

## Guarantees and limits

Under a correct configuration on a fully connected network:

- The highest reachable id becomes leader.
- After the leader fails, the next-highest reachable id takes over within
  about `election_timeout` plus the time to contact the higher ids.
- The term only grows, so stale leaders are fenced out by message rejection.

What it does not guarantee:

- **A single leader during a partition.** It is not a quorum protocol like
  Raft or Paxos and does not use majority voting, so each side of a network
  partition can elect a leader. The term resolves this when the partition
  heals; see [split brain](split-brain.md).
- **I/O fencing.** pgBully reports the election result; it does not block
  writes on a node that is not the leader or move data. See
  [limits](../operations/limits.md).

For one-active-node coordination on a reliable network (scheduled jobs, a
singleton writer, choosing a replication source) the Bully algorithm is
simple, fast and needs nothing beyond PostgreSQL.

## Complexity

For `N` nodes, the worst case (the lowest id detecting failure) is `O(N²)`
messages; the best case (the highest live id detecting failure) is `O(N)`.
Because pgBully drives elections from heartbeat timeouts and probes only
higher ids, steady-state traffic is just `O(N)` heartbeats per interval.
