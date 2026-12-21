# Concepts

How pgBully works, and what it does and does not promise.

| Page | Contents |
|---|---|
| [The Bully algorithm](bully-algorithm.md) | The election algorithm, the worker states, and the term that fences out stale leaders |
| [Architecture](architecture.md) | The background worker, shared memory, the RPC handlers, the libpq transport, and the files pgBully keeps |
| [Replication](replication.md) | How the key/value store, the replicated log and the membership replicate, and what each guarantees |
| [Split brain](split-brain.md) | How a partition can elect two leaders, how terms resolve it, what happens to data written meanwhile, and how to fence |

Read [replication](replication.md) and [split brain](split-brain.md) before
relying on the key/value store or the log for anything you cannot afford to
lose.
