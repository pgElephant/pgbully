# 002_cluster_api.pl - the standard cluster-management API.
#
# Besides its native functions, pgBully exposes the vendor-neutral interface a
# cluster manager expects from any consensus backend.  This test checks that
# the interface reports the same facts as pgBully's native functions, that it
# keeps reporting them across a failover, and that the log and key/value entry
# points fail with a precise error rather than a missing-function one.
#
# Run with:  make installcheck   (requires the IPC::Run perl module)

use strict;
use warnings;

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

my @nodes;
my @ports;

# Poll until $query on $node returns $want, or give up.
sub wait_for
{
    my ($node, $query, $want, $label) = @_;
    my $got = '';
    foreach (1 .. 100)            # ~20s at 200ms
    {
        $got = $node->safe_psql('postgres', $query);
        return 1 if $got eq "$want";
        usleep(200_000);
    }
    diag("$label: expected '$want', last saw '$got'");
    return 0;
}

# Run $sql expecting it to fail, and hand back the SQLSTATE.
sub sqlstate_of
{
    my ($node, $sql) = @_;
    my ($rc, $out, $err) = $node->psql('postgres',
        "DO \$\$ BEGIN $sql; EXCEPTION WHEN others THEN RAISE NOTICE '%', SQLSTATE; END \$\$");
    return $1 if $err =~ /NOTICE:\s+(\w{5})/;
    return "no-error";
}

# ---------------------------------------------------------------------------
# Two nodes, ids 1 and 2.  Node 2 wins.
# ---------------------------------------------------------------------------

for my $i (0 .. 1)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbc$i");
    # UTF8, so the test of a long multibyte key below means something.
    $node->init(extra => ['--encoding=UTF8', '--locale=C']);
    push @nodes, $node;
    push @ports, $node->port;
}

# Node 2 is described by a postgresql:// URI and node 1 by key=value pairs,
# so both conninfo forms are exercised: libpq refuses a URI that has extra
# settings appended to it as text, which would split the cluster.
my $membership =
    "1: host=127.0.0.1 port=$ports[0] dbname=postgres user=$ENV{USER}, "
  . "2: postgresql://$ENV{USER}\@127.0.0.1:$ports[1]/postgres";

for my $i (0 .. 1)
{
    my $id = $i + 1;
    $nodes[$i]->append_conf('postgresql.conf', <<"EOC");
listen_addresses = '127.0.0.1'
shared_preload_libraries = 'pgbully'
pgbully.node_id = $id
pgbully.nodes = '$membership'
pgbully.heartbeat_interval = '300ms'
pgbully.election_timeout = '1500ms'
pgbully.connect_timeout = '1s'
EOC
}

$_->start for @nodes;
$_->safe_psql('postgres', 'CREATE EXTENSION pgbully') for @nodes;

my ($n1, $n2) = @nodes;

# ---------------------------------------------------------------------------
# 1. The extension installs cleanly
# ---------------------------------------------------------------------------
is($n1->safe_psql('postgres',
        "SELECT extversion FROM pg_extension WHERE extname = 'pgbully'"),
    '1.0', 'pgbully installs at 1.0');

like($n1->safe_psql('postgres', 'SELECT pgbully.get_version()'),
    qr/^pgbully-\d/, 'pgbully.get_version() is <name>-<version>');

# ---------------------------------------------------------------------------
# 2. The interface agrees with pgBully's native functions
# ---------------------------------------------------------------------------
ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'initial'),
    'node 2 wins the election');
ok(wait_for($n1, 'SELECT pgbully.get_leader()', '2', 'initial'),
    'node 1 sees node 2 as leader through pgbully.get_leader()');

is($n1->safe_psql('postgres',
        'SELECT pgbully.get_leader() = pgbully.leader()'),
    't', 'pgbully.get_leader() matches pgbully.leader()');
is($n1->safe_psql('postgres',
        'SELECT pgbully.get_term() = pgbully.term()'),
    't', 'pgbully.get_term() matches pgbully.term()');
is($n1->safe_psql('postgres', 'SELECT pgbully.get_worker_state()'),
    'RUNNING', 'worker reports RUNNING');
is($n1->safe_psql('postgres', 'SELECT pgbully.test()'),
    't', 'pgbully.test() passes on a configured node');

# One status row, with the interface's column names and state vocabulary.
my $status = $n2->safe_psql('postgres', <<'SQL');
SELECT node_id || '|' || state || '|' || num_nodes || '|' || (leader_id = 2)
FROM pgbully.get_cluster_status()
SQL
is($status, '2|leader|2|true', 'pgbully.get_cluster_status() row is correct');

# A follower reports "follower", never pgBully's internal "waiting".
like($n1->safe_psql('postgres', 'SELECT state FROM pgbully.get_cluster_status()'),
    qr/^(follower|candidate|leader)$/,
    'state uses the three standard names only');

# ---------------------------------------------------------------------------
# 3. Membership: address and port are recovered from each peer's conninfo
# ---------------------------------------------------------------------------
is($n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.get_nodes()'),
    '2', 'pgbully.get_nodes() lists both nodes');
is($n1->safe_psql('postgres',
        "SELECT address || ':' || port FROM pgbully.get_nodes() WHERE node_id = 2"),
    "127.0.0.1:$ports[1]", 'address and port come from the conninfo');

is($n1->safe_psql('postgres',
        "SELECT json_array_length(pgbully.get_nodes_from_raft()::json)"),
    '2', 'pgbully.get_nodes_from_raft() returns a JSON array of members');

is($n1->safe_psql('postgres',
        qq{SELECT "status" FROM pgbully.member_list WHERE "memberID" = '2'}),
    'leader', 'pgbully.member_list marks node 2 as leader');

# ---------------------------------------------------------------------------
# 4. Every view is selectable
# ---------------------------------------------------------------------------
foreach my $view (
    qw(pgbully.member_list pgbully.member_list_legacy pgbully.endpoint_status
       pgbully.endpoint_health pgbully.cluster_health pgbully.cluster_info
       pgbully.kv_status pgbully.kv_store_status pgbully.member_details
       pgbully.auth_status pgbully.alarm_list pgbully.cluster_state
       pgbully.worker_status pgbully.cluster_overview pgbully.nodes
       pgbully.endpoint_hashkv pgbully.snapshot_status pgbully.watch_status
       pgbully.log_status pgbully.command_status pgbully.apply_queue_status))
{
    my ($rc, $out, $err) = $n1->psql('postgres', "SELECT * FROM $view");
    is($rc, 0, "$view is selectable");
}

# The status views have exactly the columns, types and order of the API.
my %view_columns = (
    log_status => 'node_id integer,log_size bigint,last_index bigint,'
      . 'commit_index bigint,last_applied bigint,replicated bigint,'
      . 'committed bigint,applied bigint,errors bigint',
    command_status => 'command_id bigint,command_type text,status text,'
      . 'queued boolean,node_id integer,key text,client_id text,'
      . 'error_message text',
    apply_queue_status => 'queue_depth bigint,queue_capacity integer,'
      . 'entries_enqueued bigint,entries_dequeued bigint,'
      . 'dropped_queue_full bigint,dropped_too_large bigint,'
      . 'dropped_no_worker bigint,entries_rejected bigint,'
      . 'last_applied_index bigint,retry_index bigint,retry_attempts bigint,'
      . 'command_queue_depth integer');
foreach my $view (sort keys %view_columns)
{
    is($n1->safe_psql('postgres', qq{
        SELECT string_agg(attname || ' ' || format_type(atttypid, atttypmod), ','
                          ORDER BY attnum)
        FROM pg_attribute
        WHERE attrelid = 'pgbully.$view'::regclass AND attnum > 0}),
        $view_columns{$view}, "pgbully.$view has the API's columns");
}
is($n1->safe_psql('postgres',
        'SELECT node_id = pgbully.node_id() FROM pgbully.log_status'),
    't', 'log_status reports this node');
is($n1->safe_psql('postgres', q{
    SELECT queue_capacity IS NULL AND retry_index IS NULL AND retry_attempts IS NULL
    FROM pgbully.apply_queue_status}),
    't', 'apply_queue_status leaves what pgBully does not track NULL');

# ---------------------------------------------------------------------------
# 5. Runtime membership changes
# ---------------------------------------------------------------------------
# Membership changes run on the leader, node 2.  Node 7 does not exist, but
# nodes 1 and 2 are a majority of the three.
is($n2->safe_psql('postgres', "SELECT pgbully.add_node(7, '10.99.0.7', 5432)"),
    't', 'pgbully.add_node() accepts a new member');
is($n2->safe_psql('postgres',
        'SELECT address || $$:$$ || port FROM pgbully.get_nodes() WHERE node_id = 7'),
    '10.99.0.7:5432', 'the synthesized conninfo round-trips');
is($n2->safe_psql('postgres', 'SELECT pgbully.remove_node(7)'),
    't', 'pgbully.remove_node() drops it again');
is($n2->safe_psql('postgres', 'SELECT count(*) FROM pgbully.get_nodes()'),
    '2', 'membership is back to two nodes');

# The leader may not remove itself.
isnt(sqlstate_of($n2, 'PERFORM pgbully.remove_node(2)'), 'no-error',
    'a node cannot remove itself');

# ---------------------------------------------------------------------------
# 5b. A NULL argument returns NULL instead of reaching the C code
# ---------------------------------------------------------------------------
foreach my $call (
    'pgbully.add_node(9, NULL, 5432)', 'pgbully.add_node(NULL, $$h$$, 5432)',
    'pgbully.add_node(9, $$h$$, NULL)', 'pgbully.remove_node(NULL)',
    'pgbully.set_debug(NULL)', 'pgbully.kv_get(NULL)',
    'pgbully.kv_exists(NULL)')
{
    is($n1->safe_psql('postgres', "SELECT $call IS NULL"),
        't', "$call returns NULL");
}
is($n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.get_nodes()'),
    '2', 'and none of them changed the membership');

is(sqlstate_of($n1,
        'PERFORM pgbully.rpc_kv_apply(NULL, NULL, false, 1, 1)'),
    '22004', 'rpc_kv_apply() refuses a NULL key');

# ---------------------------------------------------------------------------
# 5c. State that changes under a running query is VOLATILE
# ---------------------------------------------------------------------------
is($n1->safe_psql('postgres', <<'SQL'),
SELECT string_agg(p.proname, ',' ORDER BY p.proname)
FROM pg_proc p
JOIN pg_namespace n ON n.oid = p.pronamespace
WHERE n.nspname = 'pgbully'
  AND p.proname IN ('get_leader', 'get_term', 'get_worker_state',
                    'get_version', 'is_leader', 'node_id', 'leader',
                    'term', 'state', 'status', 'peers')
  AND p.provolatile <> 'v'
SQL
    '', 'leader, term, state and version functions are VOLATILE');

# ---------------------------------------------------------------------------
# 5d. Exactly the read-only functions are granted to PUBLIC
# ---------------------------------------------------------------------------
my $public_fns = join(',', sort qw(
    node_id leader is_leader term state status peers
    get_cluster_status get_nodes get_nodes_from_raft get_nodes_json
    get_worker_state get_version get_leader get_term get_queue_status
    get_command_status get_apply_queue_stats
    kv_get kv_exists kv_list_keys kv_get_stats
    log_get_entry log_get_stats log_get_replication_status get_applied_index));

is($n1->safe_psql('postgres', <<'SQL'),
SELECT string_agg(p.proname, ',' ORDER BY p.proname)
FROM pg_proc p
JOIN pg_namespace n ON n.oid = p.pronamespace
WHERE n.nspname = 'pgbully'
  AND EXISTS (SELECT 1
              FROM aclexplode(coalesce(p.proacl, acldefault('f', p.proowner))) a
              WHERE a.grantee = 0 AND a.privilege_type = 'EXECUTE')
SQL
    $public_fns, 'PUBLIC may execute the read-only functions and nothing else');

# An ordinary role can read, but not write or change membership.
$n2->safe_psql('postgres', 'CREATE ROLE reader LOGIN');
$n2->safe_psql('postgres', 'GRANT USAGE ON SCHEMA pgbully TO reader');
is($n2->safe_psql('postgres', 'SET ROLE reader; SELECT pgbully.is_leader()'),
    't', 'an ordinary role can ask who leads');
is(sqlstate_of($n2, "SET LOCAL ROLE reader; PERFORM pgbully.kv_put('x', 'y')"),
    '42501', 'but cannot write to the store');
is(sqlstate_of($n2, 'SET LOCAL ROLE reader; PERFORM pgbully.remove_node(1)'),
    '42501', 'or change the membership');

# ---------------------------------------------------------------------------
# 6. The key/value store
# ---------------------------------------------------------------------------

# n2 leads, so n1 must refuse a write and say who to ask.
my ($rc6, $out6, $err6) = $n1->psql('postgres', "SELECT pgbully.kv_put('a', '1')");
isnt($rc6, 0, 'a write on a follower is refused');
like($err6, qr/not the leader/, 'the refusal says this node is not the leader');
like($err6, qr/Node 2 currently leads/, 'and names the leader');

is($n2->safe_psql('postgres', "SELECT pgbully.kv_put('app/mode', 'active')"),
    't', 'the leader accepts a write');
is($n2->safe_psql('postgres', "SELECT pgbully.kv_get('app/mode')"),
    'active', 'the leader reads it back');

# The write is pushed before kv_put() returns, so it is already on n1.
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('app/mode')"),
    'active', 'the follower has it without waiting');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_exists('app/mode')"),
    't', 'kv_exists() agrees');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_exists('nope')"),
    'f', 'and says so for a key that is not there');

$n2->safe_psql('postgres', "SELECT pgbully.kv_put('app/owner', 'node2')");
is($n1->safe_psql('postgres', 'SELECT pgbully.kv_list_keys()'),
    '["app/mode","app/owner"]', 'kv_list_keys() returns a JSON array, in order');

is($n2->safe_psql('postgres', "SELECT pgbully.kv_delete('app/owner')"),
    't', 'the leader deletes a key');
is($n2->safe_psql('postgres', "SELECT pgbully.kv_delete('app/owner')"),
    'f', 'deleting it again reports it was not there');
is($n1->safe_psql('postgres',
        "SELECT coalesce(pgbully.kv_get('app/owner'), 'gone')"),
    'gone', 'the deletion reached the follower');

# A row from a term older than ours is a deposed leader talking; drop it.
#
# Probe the leader, not a follower, and take the next version rather than
# inventing a large one: a follower left holding a version the leader has not
# reached would correctly decide the leader is behind and push the row back,
# which is the reconciliation working, not a fencing failure.
my $term = $n2->safe_psql('postgres', 'SELECT pgbully.term()');
my $next = $n2->safe_psql('postgres',
    'SELECT last_applied_index + 1 FROM pgbully.kv_get_stats()');

$n2->safe_psql('postgres',
    "SELECT pgbully.rpc_kv_apply('stale', 'ghost', false, $next, 0)");
is($n2->safe_psql('postgres', "SELECT coalesce(pgbully.kv_get('stale'), 'gone')"),
    'gone', 'a write stamped with a stale term is fenced out');

$n2->safe_psql('postgres',
    "SELECT pgbully.rpc_kv_apply('fenced', 'ok', false, $next, $term)");
is($n2->safe_psql('postgres', "SELECT coalesce(pgbully.kv_get('fenced'), 'gone')"),
    'ok', 'the same write in the current term is accepted');

is($n2->safe_psql('postgres', <<'SQL'),
SELECT proretset FROM pg_proc
WHERE oid = 'pgbully.kv_get_stats()'::regprocedure
SQL
    't', 'kv_get_stats() is declared as returning a set');
is($n2->safe_psql('postgres', 'SELECT count(*) FROM pgbully.kv_get_stats()'),
    '1', 'and returns exactly one row');

my $stats = $n2->safe_psql('postgres',
    'SELECT active_entries > 0 AND puts > 0 FROM pgbully.kv_get_stats()');
is($stats, 't', 'kv_get_stats() reports real numbers');

isnt($n2->safe_psql('postgres',
        'SELECT last_applied_index FROM pgbully.kv_get_stats()'),
    '0', 'the store has a non-zero version');

# Reset clears every reachable node, not just the leader, and stays cleared:
# a node left holding a higher version would otherwise push the rows back.
$n2->safe_psql('postgres', 'SELECT pgbully.kv_reset()');
ok(wait_for($n2, 'SELECT pgbully.kv_list_keys()', '[]', 'kv_reset leader'),
    'kv_reset() empties the leader, and it stays empty');
ok(wait_for($n1, 'SELECT pgbully.kv_list_keys()', '[]', 'kv_reset follower'),
    'and the follower');

# The log functions are declared STRICT where they take arguments.
is($n1->safe_psql('postgres', <<'SQL'),
SELECT string_agg(p.oid::regprocedure::text, ',' ORDER BY 1)
FROM pg_proc p
WHERE p.pronamespace = 'pgbully'::regnamespace
  AND p.proname IN ('replicate_entry', 'log_append', 'log_commit', 'log_apply',
                    'log_get_entry', 'record_applied_index')
  AND NOT p.proisstrict
SQL
    '', 'the log functions that take arguments are STRICT');

# ---------------------------------------------------------------------------
# 6-local. Local writes touch one node only
# ---------------------------------------------------------------------------
is($n1->safe_psql('postgres', "SELECT pgbully.kv_put_local('local/x', 'mine')"),
    't', 'kv_put_local() works on a follower');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('local/x')"),
    'mine', 'and the follower reads it back');
is($n2->safe_psql('postgres', "SELECT coalesce(pgbully.kv_get('local/x'), 'absent')"),
    'absent', 'but it never reaches the leader');

$n1->safe_psql('postgres', "SELECT pgbully.kv_put_local('local/y', 'mine')");
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('local/y', 'leader')");
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('local/y')"),
    'leader', 'the next write of the key from the leader replaces a local one');

is($n1->safe_psql('postgres', "SELECT pgbully.kv_delete_local('local/x')"),
    't', 'kv_delete_local() removes a live key');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_delete_local('local/x')"),
    'f', 'and reports false once it is gone');
is($n2->safe_psql('postgres', "SELECT pgbully.kv_get('local/y')"),
    'leader', 'local writes on a follower left the leader alone');
is($n1->safe_psql('postgres',
        'SELECT pgbully.kv_put_local(NULL, $$v$$) IS NULL AND pgbully.kv_delete_local(NULL) IS NULL'),
    't', 'both are STRICT');
is(sqlstate_of($n2, "SET LOCAL ROLE reader; PERFORM pgbully.kv_put_local('x', 'y')"),
    '42501', 'and neither is granted to PUBLIC');

# ---------------------------------------------------------------------------
# 6a. What became of each command, and the apply path's health
# ---------------------------------------------------------------------------
is($n2->safe_psql('postgres', <<'SQL'),
SELECT status FROM pgbully.get_command_status()
WHERE command_type = 'kv_put' AND key = 'app/mode'
ORDER BY command_id LIMIT 1
SQL
    'applied', 'a completed kv_put() is listed as applied');
is($n2->safe_psql('postgres', <<'SQL'),
SELECT status || '|' || error_message FROM pgbully.get_command_status()
WHERE command_type = 'kv_delete' AND key = 'app/owner'
ORDER BY command_id DESC LIMIT 1
SQL
    'failed|key does not exist',
    'deleting a missing key is listed as failed, with the reason');
is($n2->safe_psql('postgres', <<'SQL'),
SELECT count(*) FROM pgbully.get_command_status()
WHERE queued OR client_id IS NULL
SQL
    '0', 'nothing is left queued, and every command has a client id');
is($n2->safe_psql('postgres', <<'SQL'),
SELECT string_agg(command_type || ':' || node_id || ':' || status, ',' ORDER BY command_id)
FROM pgbully.get_command_status()
WHERE command_type IN ('add_node', 'remove_node')
SQL
    'add_node:7:applied,remove_node:7:applied,remove_node:2:failed',
    'membership changes are listed with their node and outcome');

is($n1->safe_psql('postgres', <<'SQL'),
SELECT entries_enqueued > 0 AND entries_enqueued = entries_dequeued
       AND queue_depth = 0 AND command_queue_depth = 0
       AND last_applied_index > 0
FROM pgbully.get_apply_queue_stats()
SQL
    't', 'the follower counts the rows it applied from the leader');
cmp_ok($n2->safe_psql('postgres',
        'SELECT entries_rejected FROM pgbully.get_apply_queue_stats()'),
    '>=', 1, 'and the stale-term row is counted as rejected');

# ---------------------------------------------------------------------------
# 6b. A node that was down does not take the cluster backwards
# ---------------------------------------------------------------------------
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('k1', 'v1')");

$n2->stop('immediate');
ok(wait_for($n1, 'SELECT pgbully.is_leader()', 't', 'kv failover'),
    'node 1 takes over so it can write');
$n1->safe_psql('postgres', "SELECT pgbully.kv_put('k2', 'written-while-2-was-down')");

$n2->start;
ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'kv reclaim'),
    'node 2 bullies its way back to leader');

# Node 2 won on its id, not on how current its store was. Node 1 must hand
# back what it is missing, or k2 is silently lost.
ok(wait_for($n2, "SELECT coalesce(pgbully.kv_get('k2'), 'LOST')",
        'written-while-2-was-down', 'kv reconcile'),
    'the write made while node 2 was down survives its return');
is($n2->safe_psql('postgres', "SELECT pgbully.kv_get('k1')"),
    'v1', 'and the older key is still there');

# ---------------------------------------------------------------------------
# 7. Failover is visible through the interface
# ---------------------------------------------------------------------------
$n2->stop('immediate');

ok(wait_for($n1, 'SELECT pgbully.is_leader()', 't', 'failover'),
    'node 1 takes over');
is($n1->safe_psql('postgres', 'SELECT pgbully.get_leader()'),
    '1', 'pgbully.get_leader() follows the failover');
is($n1->safe_psql('postgres', 'SELECT state FROM pgbully.get_cluster_status()'),
    'leader', 'cluster status follows the failover');
is($n1->safe_psql('postgres',
        qq{SELECT "status" FROM pgbully.member_list WHERE "memberID" = '2'}),
    'unavailable', 'the stopped node shows as unavailable');

# ---------------------------------------------------------------------------
# 8. A long multibyte key is cut at a character boundary
#
# get_command_status() keeps the key in a fixed-size buffer.  Cutting it
# byte-wise would split a two-byte character and return invalid text.
# ---------------------------------------------------------------------------
my $mbkey = "repeat(U&'\\00E9', 200)";
$n1->safe_psql('postgres', qq{
SET pgbully.kv_write_timeout = 100;
SELECT pgbully.kv_put($mbkey, 'v');
});
is($n1->safe_psql('postgres', qq{
SELECT octet_length(key) % 2 = 0 AND starts_with($mbkey, key)
FROM pgbully.get_command_status()
WHERE command_id = (SELECT max(command_id) FROM pgbully.get_command_status())}),
    't', 'a long multibyte key is truncated between characters');

$n1->stop('immediate');

done_testing();
