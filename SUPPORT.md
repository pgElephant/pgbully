# Getting help

## Documentation first

Most questions are answered in the docs:

| Question | Document |
|---|---|
| How do I build and install it? | [docs/getting-started/installation.md](docs/getting-started/installation.md) |
| How do I get a cluster running? | [docs/getting-started/quick-start.md](docs/getting-started/quick-start.md) |
| What does each setting do? | [docs/user-guide/configuration.md](docs/user-guide/configuration.md) |
| What SQL can I call? | [docs/user-guide/sql-functions.md](docs/user-guide/sql-functions.md) |
| How do I drive it from a cluster manager? | [docs/user-guide/cluster-api.md](docs/user-guide/cluster-api.md) |
| How does the algorithm behave? | [docs/concepts/bully-algorithm.md](docs/concepts/bully-algorithm.md) |
| It is not electing a leader | [docs/operations/troubleshooting.md](docs/operations/troubleshooting.md) |
| Something more general | [docs/operations/faq.md](docs/operations/faq.md) |

## Asking a question

Open a [discussion](https://github.com/pgElephant/pgbully/discussions) for
usage questions, design questions, and "is this the right tool for my case".

## Reporting a bug

Open an [issue](https://github.com/pgElephant/pgbully/issues/new/choose). The
report is much easier to act on with:

- your PostgreSQL version and platform;
- the `pgbully.*` settings from every node;
- `SELECT * FROM pgbully.status();` and `SELECT * FROM pgbully.peers();` from
  each node;
- the server log lines matching `pgbully:` from around the time of the problem
  (`SELECT pgbully.set_debug(true);` makes the worker much more talkative).

## Reporting a vulnerability

Please do **not** open a public issue. See [SECURITY.md](SECURITY.md).

## Commercial support

pgBully is maintained by pgEdge, Inc. For commercial support, contact
<support@pgedge.com>.
