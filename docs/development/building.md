# Building and packaging

## Building with PGXS

pgBully uses PostgreSQL's PGXS build system. You need the server
development headers of the PostgreSQL you build for, libpq and its headers,
a C compiler and `make`:

```bash
make PG_CONFIG=/path/to/pg_config
sudo make install PG_CONFIG=/path/to/pg_config
```

The `Makefile` builds one shared library, `pgbully`, from the sources in
`src/`, links it against libpq, and installs it with `pgbully.control` and
`sql/pgbully--2.0.sql`. It refuses to build against PostgreSQL older than
15, which lacks the `shmem_request_hook` pgBully needs.

The same sources build against PostgreSQL 15, 16, 17 and 18. Differences
between versions are hidden behind `include/compat.h`; the only thing that
changes between targets is the `pg_config` you build with:

```bash
for v in 15 16 17 18; do
    make clean
    make PG_CONFIG=/usr/lib/postgresql/$v/bin/pg_config
    sudo make install PG_CONFIG=/usr/lib/postgresql/$v/bin/pg_config
done
```

`sudo` does not pass `PG_CONFIG` through the environment, so give it on the
command line as above; otherwise `make install` uses whichever `pg_config`
is first on root's `PATH`.

CI builds with warnings as errors. Do the same before submitting a change:

```bash
make COPT=-Werror PG_CONFIG=/path/to/pg_config
```

PGXS appends `COPT` to the compiler flags.

### Layout

| Path | Contents |
|---|---|
| `src/pgbully.c` | module initialization and hook registration |
| `src/config.c` | GUCs and parsing of the membership settings |
| `src/shmem.c` | the shared-memory control block and the term file |
| `src/worker.c` | the background worker and the Bully state machine |
| `src/transport.c` | the libpq transport to peers |
| `src/rpc.c` | the election RPC handlers and the native monitoring functions |
| `src/kv.c` | the key/value store |
| `src/log.c` | the replicated log |
| `src/membership.c` | leader-owned, persisted membership |
| `src/cluster_api.c`, `src/commands.c` | the cluster-manager interface and the command ring |
| `include/pgbully.h`, `include/compat.h` | shared declarations and the PostgreSQL 15 to 18 shims |
| `sql/pgbully--*.sql` | the install and upgrade scripts |

[Architecture](../concepts/architecture.md) explains how the parts fit
together.

### The extension version

`main` is the development line for version 2.0, which is not released.
Version 1.0 is released and maintained on the `V1_STABLE` branch, where fixes
are back-patched.

Three scripts are installed:

| Script | Purpose |
|---|---|
| `sql/pgbully--2.0.sql` | creates 2.0 from scratch |
| `sql/pgbully--1.0.sql` | the released 1.0 script, unchanged, so that 1.0 can still be installed |
| `sql/pgbully--1.0--2.0.sql` | upgrades a 1.0 install with `ALTER EXTENSION pgbully UPDATE` |

A change to the SQL objects goes into `sql/pgbully--2.0.sql` and, with the
same effect, into `sql/pgbully--1.0--2.0.sql`, including its `GRANT` or
`REVOKE`. `t/013_upgrade.pl` fails if an upgraded install differs from a fresh
one. Never edit `sql/pgbully--1.0.sql`.

## Packaging

The `packaging/` directory builds release artifacts from a git revision:

| Script | Produces |
|---|---|
| `packaging/source-tarball.sh [REV [OUTDIR]]` | `pgbully-VERSION.tar.gz` from the tracked files at `REV` (default `HEAD`, into `dist/`), `VERSION` being `default_version` in `pgbully.control` at that revision; files marked `export-ignore` in `.gitattributes` are left out |
| `packaging/debian/build.sh TARBALL PG_MAJOR OUTDIR` | `postgresql-PG_MAJOR-pgbully_VERSION-1~CODENAME_ARCH.deb`, built with `dpkg-buildpackage` from `control.in`, `rules.in` and `copyright` |
| `packaging/rpm/build.sh TARBALL PG_MAJOR OUTDIR` | `pgbully_PG_MAJOR-VERSION-1.DIST.ARCH.rpm`, built from `pgbully.spec` against the PGDG layout (`/usr/pgsql-PG_MAJOR`) |

Each package build takes the source tarball, so build that first:

```bash
tarball=$(packaging/source-tarball.sh)
packaging/debian/build.sh "$tarball" 18 out/      # on Ubuntu, with the PGDG packages
packaging/rpm/build.sh    "$tarball" 18 out/      # on Enterprise Linux
```

The RPM build checks that the tarball's version matches the spec's
`Version`. Install the RPM build dependencies first, for example with
`dnf builddep --define "pgmajorversion 18" packaging/rpm/pgbully.spec`; the
Debian build checks its own with `dpkg-buildpackage`.

## Workflows

| Workflow | Runs | Does |
|---|---|---|
| `.github/workflows/packages.yml` | called by CI and Release, or by hand | builds the source tarball and every requested DEB (Ubuntu 22.04 and 24.04) and RPM (Enterprise Linux 8 and 9) for every requested PostgreSQL version and architecture (amd64, arm64), installs each package in a clean container, and runs `test/integration.sh` against the installed files |
| `.github/workflows/release.yml` | on a `v*` tag, or by hand with a tag | checks that the tag, `default_version` in `pgbully.control`, `Version` in `pgbully.spec` and a `CHANGELOG.md` section agree, builds every package through `packages.yml`, and attaches them with the tarball and `SHA256SUMS` to the GitHub release |
| `.github/workflows/ci.yml` | on pushes to `main` and pull requests | lint, build and test; see [testing](testing.md#continuous-integration) |
| `.github/workflows/docs.yml` | on changes to `docs/`, `mkdocs.yml` or `docs-requirements.txt` | builds this site with `mkdocs build --strict` and publishes it from `main` |

## Building the documentation

```bash
pip install -r docs-requirements.txt
mkdocs serve      # preview on http://127.0.0.1:8000
mkdocs build --strict
```

The strict build fails on a broken link or a link to a missing heading, as
CI does.
