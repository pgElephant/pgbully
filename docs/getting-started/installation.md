# Installation

pgBully supports PostgreSQL **15, 16, 17 and 18** on Linux and macOS. It must
be installed on **every** node of the cluster.

## From a package

Each [release](https://github.com/pgElephant/pgbully/releases) carries DEB
packages for Ubuntu 22.04 and 24.04 and RPM packages for Enterprise Linux 8
and 9, for amd64 and arm64, one per PostgreSQL major version. They expect
PostgreSQL from the PGDG repositories (apt.postgresql.org or
download.postgresql.org).

| Platform | Package | Installs into |
|---|---|---|
| Ubuntu | `postgresql-NN-pgbully` | the `pg_config` directories of `postgresql-NN` |
| Enterprise Linux | `pgbully_NN` | `/usr/pgsql-NN` |

```bash
# Ubuntu, PostgreSQL 18
sudo apt-get install ./postgresql-18-pgbully_1.0-1~noble_amd64.deb

# Enterprise Linux 9, PostgreSQL 18
sudo dnf install ./pgbully_18-1.0-1.el9.x86_64.rpm
```

`SHA256SUMS` on the release page lists the checksum of every file.

## From source

You need:

- PostgreSQL 15 or newer **with the server development headers**
  (`postgresql-server-dev-NN` on Debian and Ubuntu, `postgresqlNN-devel` on
  Enterprise Linux, or a source build);
- libpq and its headers (pgBully links against libpq to reach its peers);
- a C compiler and `make`.

Check that `pg_config` names the server you mean to install into:

```bash
pg_config --version      # must report 15.x, 16.x, 17.x or 18.x
```

Then, from a checkout or a release tarball:

```bash
make PG_CONFIG=/path/to/pg_config
sudo make install PG_CONFIG=/path/to/pg_config
```

Leave out `PG_CONFIG=...` if the right `pg_config` is first on your `PATH`.
The build refuses to run against PostgreSQL older than 15. `make install`
copies three files into the directories `pg_config` reports:

| File | Destination |
|---|---|
| `pgbully.so` (`.dylib` on macOS) | `$(pg_config --pkglibdir)` |
| `pgbully.control` | `$(pg_config --sharedir)/extension/` |
| `pgbully--<version>.sql` | `$(pg_config --sharedir)/extension/` |

Building for several PostgreSQL versions, and building the packages yourself,
are covered in [building](../development/building.md).

## Enable the extension

pgBully runs a background worker and reserves shared memory, so it must be
preloaded. In `postgresql.conf`:

```ini
shared_preload_libraries = 'pgbully'
```

If another library is already listed, append pgBully to the list, for
example `'pg_stat_statements,pgbully'`.

Then give the node its identity and the cluster membership:

```ini
pgbully.node_id = 1
pgbully.nodes   = '1: host=10.0.0.1 port=5432 dbname=postgres, 2: host=10.0.0.2 port=5432 dbname=postgres, 3: host=10.0.0.3 port=5432 dbname=postgres'
```

[Configuration](../user-guide/configuration.md) documents every setting,
including the named-member alternative `pgbully.name` and
`pgbully.initial_cluster`.

Restart PostgreSQL (a reload does not load a `shared_preload_libraries`
entry), then create the extension in the database that the connection strings
name:

```sql
CREATE EXTENSION pgbully;
SELECT * FROM pgbully.status();
```

`CREATE EXTENSION` installs the native functions, the
[cluster-manager API](../user-guide/cluster-api.md), the key/value store and
the replicated log; there is nothing else to enable.

## Checklist for every node

- `shared_preload_libraries` includes `pgbully`, and the server was
  **restarted** after the change.
- The node's id is unique and appears in the membership list.
- The membership list is the same on every node.
- Each connection string names a `dbname` in which `CREATE EXTENSION pgbully`
  has been run, and an authentication path (`pg_hba.conf`, a password file)
  that lets the other nodes connect. The node must also be able to reach
  itself through its own entry: the leader stores its own log entries over
  that connection.
- `CREATE EXTENSION pgbully` has been run in that database.

`SELECT pgbully.test();` checks the local part of this list; see
[troubleshooting](../operations/troubleshooting.md).

## Uninstall

```sql
DROP EXTENSION pgbully;
```

Remove `pgbully` from `shared_preload_libraries`, restart, and remove the
files with your package manager or with:

```bash
sudo make uninstall PG_CONFIG=/path/to/pg_config
```

pgBully's own files, `pgbully.term` and `pgbully.members`, stay in the data
directory (or in `pgbully.data_dir`); delete them by hand if you will not
install pgBully again.
