# Upgrading

!!! note
    Version 2.0 is in development on `main` and is not released. This page
    describes the upgrade path that 2.0 will ship with.

An upgrade has two parts on every node: installing the new build (the shared
library and the SQL scripts), which needs a server restart because pgBully is
loaded through `shared_preload_libraries`, and updating the extension's SQL
objects with `ALTER EXTENSION`.

## Upgrading one node

1. Install the new package, or run `make install` from the new source. This
   installs `pgbully--2.0.sql` and the upgrade script `pgbully--1.0--2.0.sql`
   next to the scripts already there.
2. Restart PostgreSQL so it loads the new library.
3. In the database where pgBully is installed, run:

    ```sql
    ALTER EXTENSION pgbully UPDATE TO '2.0';
    SELECT extversion FROM pg_extension WHERE extname = 'pgbully';
    ```

The new library works with the 1.0 SQL objects too, so the node takes part in
the cluster between the restart and the `ALTER EXTENSION`.

## Upgrading a running cluster

Upgrade one node at a time. Nodes at 1.0 and 2.0 elect a leader and replicate
to each other while the upgrade is in progress.

1. Upgrade the followers first, one at a time, waiting after each until it
   follows the leader again:

    ```sql
    SELECT pgbully.get_leader();   -- on the upgraded node
    ```

2. Upgrade the leader last. While it restarts, the next-highest node takes
   over within `pgbully.election_timeout`, and the leader takes leadership
   back when it returns, since it has the highest id. Plan for these two
   changes of leader.
3. Check that every node reports version 2.0 and the same key/value store:

    ```sql
    SELECT extversion FROM pg_extension WHERE extname = 'pgbully';
    SELECT * FROM pgbully.endpoint_hashkv;
    ```

Writes made while a node is restarting are held by the remaining majority and
caught up by the node when it returns.

## Downgrading

There is no downgrade script. To go back to 1.0, restore the node from a
backup taken before the upgrade, or drop the extension and create it again at
1.0, which loses its key/value store and log on that node; it then catches
up from the leader.
