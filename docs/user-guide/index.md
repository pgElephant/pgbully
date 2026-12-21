# User guide

How to configure and use a pgBully cluster.

| Page | Contents |
|---|---|
| [Configuration](configuration.md) | Every `pgbully.*` setting, its default and context, and how to tune the timeouts |
| [Tutorial](tutorial.md) | A hands-on walkthrough on one machine: election, failover, the key/value store, the replicated log, and membership changes |
| [Cluster operations](cluster-operations.md) | Adding and removing nodes, joining a running cluster, draining a node, forcing an election, and acting on leadership in an application |
| [SQL functions](sql-functions.md) | Reference for the native functions, the `rpc_*` handlers, and permissions |
| [Cluster-manager API](cluster-api.md) | Reference for the vendor-neutral interface: membership, introspection, the key/value store, the replicated log, and the status views |

Every setting is documented once, in [configuration](configuration.md), and
every function and view once, in [SQL functions](sql-functions.md) or the
[cluster-manager API](cluster-api.md). Other pages link to them.
