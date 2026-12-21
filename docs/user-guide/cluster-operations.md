# Cluster operations

Day-to-day changes to a running cluster: membership, joining, draining,
elections, and acting on leadership in an application. The
[tutorial](tutorial.md) runs each of these on one machine.

## Adding and removing nodes

### Through the leader

`pgbully.add_node(id, address, port)` and `pgbully.remove_node(id)` change
the membership of the whole cluster. Run them **on the leader**; on a
follower they raise an error that names the leader.

```sql
SELECT pgbully.add_node(4, '10.0.0.4', 5432);
SELECT pgbully.remove_node(1);
```

The leader numbers the new list with its term and the next version, saves
it, and pushes it to every member of the old and the new list. Each call
returns `true` once a majority of the **new** list, the leader included,
holds it. Short of a majority it returns `false` with a warning; the change
is still in effect on the leader and on the members that received it, the
rest pick it up from the leader's heartbeats when they are reachable again,
and `pgbully.get_command_status()` lists it as `proposed`.

Things to know:

- **The list is saved.** Every node writes the list it holds to
  `pgbully.members` and reads it back at startup. Once the membership has
  been changed at runtime, `pgbully.nodes` and `pgbully.initial_cluster` are
  ignored on every node that holds a saved list; they only seed the list a
  node starts with. Keep them roughly current for new nodes, but make
  changes through the functions.
- **A member that was down catches up.** The leader advertises the term and
  version of its list on every heartbeat; a member with an older list pulls
  the current one, and a member with a newer list (because the leader itself
  missed a change) hands it to the leader.
- **The connection string is built for you.** `add_node()` makes a conninfo
  of `host`, `port`, and the `dbname` and `user` of an existing member. Other
  keywords (`sslmode`, `password`, and so on) are not carried over; put them
  in the server's environment (for example `PGSSLMODE`) or in a password file
  so that they apply to every peer connection.
- **Re-pointing a member.** Calling `add_node()` with an existing id replaces
  that member's address and port.
- **Outranking the leader.** If the new member's id is higher than the
  leader's, an election follows and the new member takes over.
- **The leader cannot remove itself.** To take the leader out, drain it (see
  [below](#draining-a-node)), then remove it on the new leader.
- **Remove a node while it is reachable**, so that it receives the new list,
  learns it is out, and goes idle. A node removed while it was down still
  believes in its old list when it returns, and may elect itself. The
  members do not follow it: their membership is newer than its own, so they
  answer its coordinator and heartbeat messages with a higher term, which
  makes it step down, and they refuse its
  key/value, log and membership calls. On stepping down it pulls the
  member's newer list, finds itself gone, and goes idle. It may report itself
  as leader for the moment that takes. To keep it out of the cluster
  entirely, set `pgbully.enabled = off` on it or delete its
  `pgbully.members` before starting it again.

The functions' full reference is in the
[cluster-manager API](cluster-api.md#cluster-lifecycle).

### Through the configuration

Before the membership has ever been changed at runtime, you can also change
it by editing the configuration:

1. Update `pgbully.nodes` (or `pgbully.initial_cluster`) to the new list
   **on every node**, and reload each one with `SELECT pg_reload_conf()`.
2. On a new node, also set its id or name (a restart setting) and run
   `CREATE EXTENSION pgbully`.

Keep the list under configuration management so all nodes agree. To go back
to configuration-driven membership after a runtime change, stop each node,
delete its `pgbully.members`, and start it.

## Joining a running cluster

A new node started with an ordinary configuration takes part in elections
at once, and if it has the highest id it elects itself in the cluster its
configuration describes. The members ignore it until it is added, but it
reports itself as leader in the meantime. To join cleanly:

1. On the new node, configure the cluster as it stands plus the node itself,
   and set `pgbully.initial_cluster_state = 'existing'`:

    ```ini
    pgbully.name                  = 'db4'
    pgbully.initial_cluster       = '1:db1=host=db1 dbname=postgres, 2:db2=host=db2 dbname=postgres, 3:db3=host=db3 dbname=postgres, 4:db4=host=db4 dbname=postgres'
    pgbully.initial_cluster_state = 'existing'
    ```

    Explicit ids keep the new node's id independent of list order.
    `pgbully.node_id` and `pgbully.nodes` work the same way.

2. Start it with an empty key/value store and run `CREATE EXTENSION
   pgbully`. It stays passive: it never elects itself, answers election
   messages as not taking part, and logs that it is waiting to be added.

3. On the leader:

    ```sql
    SELECT pgbully.add_node(4, 'db4', 5432);
    ```

    The new node receives the membership, saves it, and takes part from then
    on. If it outranks the leader, it takes over.

The new node catches the key/value store up from the cluster. Its replicated
log fills in when it pulls from the leader on a read or, if it becomes
leader, before its first append; see [replication](../concepts/replication.md).

After the first restart the node starts from its saved membership, and
`pgbully.initial_cluster_state` no longer matters.

## Draining a node

To take a node out of elections without removing it, for maintenance or to
move leadership off it, turn `pgbully.enabled` off and reload:

```sql
ALTER SYSTEM SET pgbully.enabled = off;
SELECT pg_reload_conf();
```

The node gives up leadership at once, reports `follower`, and
answers election messages as not taking part, so the next-highest node takes
over within an election timeout. It stays in the membership and keeps
receiving key/value and log replication. To bring it back:

```sql
ALTER SYSTEM RESET pgbully.enabled;
SELECT pg_reload_conf();
```

If it has the highest id, it takes leadership back at once.

## Forcing an election

```sql
SELECT pgbully.force_election();
```

asks the local worker to run an election now, regardless of its timers. The
outcome is the same as any election, the highest reachable id wins, so this
does not move leadership to a lower node; drain the leader for that. It is
useful in tests and to hasten convergence after a configuration change. It is
restricted to superusers unless granted.

## Using leadership in an application

pgBully reports who leads; acting on it is up to you. `pgbully.is_leader()`
is the guard for leader-only work and is executable by every role.

**A singleton job.** Run it everywhere on a schedule; only the leader does
the work:

```sql
DO $$
BEGIN
    IF pgbully.is_leader() THEN
        PERFORM run_scheduled_maintenance();
    END IF;
END
$$;
```

**Health checks and routing.** A proxy or load balancer that should send
traffic only to the leader can use `SELECT pgbully.is_leader()` as its
health check.

**Choosing a target.** An application that knows every node can ask any of
them `SELECT pgbully.leader()` and connect to that node.

**Cluster-wide settings.** Write them with `pgbully.kv_put()` on the leader
and read them with `pgbully.kv_get()` on any node.

During a network partition each side can elect its own leader, so
`is_leader()` can be true on two nodes for a while. If two nodes acting at
once would do harm, read [split brain](../concepts/split-brain.md#fencing-in-your-application)
before relying on it.
