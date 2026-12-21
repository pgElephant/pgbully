# 003_kv_replication.pl - the key/value store when a push goes missing.
#
# The leader pushes every write to its peers, and a follower that misses one
# is supposed to catch up from the leader.  This test makes pushes fail on
# purpose and checks that the follower really does recover, and that reads
# behave while it is behind.
#
# A push is made to fail by renaming pgbully.rpc_kv_apply() on the follower
# for a moment: the leader's call then fails exactly as it would against an
# unreachable node, without depending on timing.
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

my $apply_sig = 'pgbully.rpc_kv_apply(text, text, boolean, bigint, bigint)';

# Make every push to $node fail until push_resume().
sub push_block
{
    my ($node) = @_;
    $node->safe_psql('postgres',
        "ALTER FUNCTION $apply_sig RENAME TO rpc_kv_apply_off");
}

sub push_resume
{
    my ($node) = @_;
    $node->safe_psql('postgres',
        'ALTER FUNCTION pgbully.rpc_kv_apply_off(text, text, boolean, bigint, bigint)'
      . ' RENAME TO rpc_kv_apply');
}

# Rows on $node, as key=value pairs in key order, tombstones left out.
sub rows_of
{
    my ($node) = @_;
    return $node->safe_psql('postgres',
        "SELECT coalesce(string_agg(key || '=' || coalesce(value, ''), ',' ORDER BY key), '')"
      . ' FROM pgbully.kv WHERE NOT deleted');
}

for my $i (0 .. 1)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbkv$i");
    $node->init;
    push @nodes, $node;
    push @ports, $node->port;
}

my $membership = join(', ',
    map { ($_ + 1) . ": host=127.0.0.1 port=$ports[$_] dbname=postgres user=$ENV{USER}" }
      (0 .. 1));

for my $i (0 .. 1)
{
    my $id = $i + 1;
    $nodes[$i]->append_conf('postgresql.conf', <<"EOC");
listen_addresses = '127.0.0.1'
shared_preload_libraries = 'pgbully'
pgbully.node_id = $id
pgbully.nodes = '$membership'
pgbully.heartbeat_interval = '200ms'
pgbully.election_timeout = '1500ms'
pgbully.connect_timeout = '1s'
max_prepared_transactions = 2
EOC
}

$_->start for @nodes;
$_->safe_psql('postgres', 'CREATE EXTENSION pgbully') for @nodes;

my ($n1, $n2) = @nodes;

ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'initial'),
    'node 2 leads');
ok(wait_for($n1, 'SELECT pgbully.get_leader()', '2', 'initial'),
    'node 1 follows it');

$n2->safe_psql('postgres', "SELECT pgbully.kv_put('k0', 'v0')");
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('k0')"),
    'v0', 'a write reaches the follower');

# ---------------------------------------------------------------------------
# 1. A follower behind the leader still answers in a read-only transaction
# ---------------------------------------------------------------------------
push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('ro', 'missed')");
push_resume($n1);

# Give a heartbeat (200ms) time to tell the follower it is behind.
usleep(600_000);

my ($rc, $out, $err) = $n1->psql('postgres',
    "BEGIN READ ONLY; SELECT coalesce(pgbully.kv_get('ro'), 'stale'); COMMIT;");
is($rc, 0, 'a key/value read works in a read-only transaction')
  or diag($err);

# ---------------------------------------------------------------------------
# 2. The first read after catching up sees what it caught up
# ---------------------------------------------------------------------------
is($n1->safe_psql('postgres', "SELECT coalesce(pgbully.kv_get('ro'), 'stale')"),
    'missed', 'the first read on a lagging follower returns the missed write');

push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('ro2', 'missed')");
push_resume($n1);
usleep(600_000);
is($n1->safe_psql('postgres', "SELECT pgbully.kv_exists('ro2')"),
    't', 'and so does the first kv_exists()');

push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('ro3', 'missed')");
push_resume($n1);
usleep(600_000);
like($n1->safe_psql('postgres', 'SELECT pgbully.kv_list_keys()'),
    qr/"ro3"/, 'and the first kv_list_keys()');

# ---------------------------------------------------------------------------
# 3. A reset followed by a leader restart does not rewind the version
# ---------------------------------------------------------------------------
$n2->safe_psql('postgres', 'SELECT pgbully.kv_reset()');
my $before = $n2->safe_psql('postgres',
    'SELECT last_applied_index FROM pgbully.kv_get_stats()');
cmp_ok($before, '>', 0, 'the reset leaves a non-zero version');

my $term_before = $n2->safe_psql('postgres', 'SELECT pgbully.term()');
$n2->restart;
ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'after restart'),
    'node 2 leads again after its restart');
cmp_ok($n2->safe_psql('postgres', 'SELECT pgbully.term()'), '>', $term_before,
    'with a term above the one it had before the restart');
ok(wait_for($n1, 'SELECT pgbully.get_leader()', '2', 'after restart'),
    'and node 1 follows it');

$n2->safe_psql('postgres', "SELECT pgbully.kv_put('after', 'reset')");
cmp_ok($n2->safe_psql('postgres',
        "SELECT version FROM pgbully.kv WHERE key = 'after'"),
    '>', $before, 'the first write after the restart takes a higher version');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('after')"),
    'reset', 'and reaches the follower');

# ---------------------------------------------------------------------------
# 4. A lost push is pulled even after a later push arrives
# ---------------------------------------------------------------------------
push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('hole', 'filled')");
push_resume($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('past', 'hole')");
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('past')"),
    'hole', 'the later push lands on the follower');
usleep(600_000);    # let a heartbeat advertise the leader's version
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('hole')"),
    'filled', 'and the read pulls the one that was lost');

# The same with a follower restart in between: the hole must survive it.
push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('hole2', 'filled')");
push_resume($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('past2', 'hole')");
$n1->restart;
ok(wait_for($n1, 'SELECT pgbully.get_leader()', '2', 'after follower restart'),
    'the restarted follower finds the leader');
usleep(600_000);
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('hole2')"),
    'filled', 'and still pulls the push it lost before the restart');
is(rows_of($n1), rows_of($n2), 'both nodes hold the same rows');

# ---------------------------------------------------------------------------
# 5. A missed kv_reset() is pulled like any other write
# ---------------------------------------------------------------------------
$n2->safe_psql('postgres',
    "SELECT pgbully.kv_put('r' || g, 'x') FROM generate_series(1, 3) g");
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('r3')"),
    'x', 'rows to reset reach the follower');
push_block($n1);
$n2->safe_psql('postgres', 'SELECT pgbully.kv_reset()');
push_resume($n1);
isnt(rows_of($n1), '', 'the follower missed the reset');
usleep(600_000);
is($n1->safe_psql('postgres', "SELECT pgbully.kv_exists('r1')"),
    'f', 'the next read pulls the reset');
is(rows_of($n1), rows_of($n2), 'and the follower is empty like the leader');

# ---------------------------------------------------------------------------
# 6. A follower that missed a reset cannot push the dropped rows back
# ---------------------------------------------------------------------------
$n2->safe_psql('postgres',
    "SELECT pgbully.kv_put('s' || g, 'x') FROM generate_series(1, 3) g");
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('s3')"),
    'x', 'rows to reset reach the follower again');
push_block($n1);
$n2->safe_psql('postgres', 'SELECT pgbully.kv_reset()');
push_resume($n1);
$n2->restart;
ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'leader back'),
    'the leader is back after its restart');
usleep(1_500_000);    # heartbeats, and the follower's offers, run meanwhile
is(rows_of($n2), '', 'the restarted leader did not take the reset rows back');
$n1->safe_psql('postgres', 'SELECT pgbully.kv_sync()');
is(rows_of($n1), '', 'and the follower drops them once it syncs');

# ---------------------------------------------------------------------------
# 6b. kv_sync() pulls at once, without waiting for a heartbeat
# ---------------------------------------------------------------------------
push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('synced', 'now')");
push_resume($n1);
$n1->safe_psql('postgres', 'SELECT pgbully.kv_sync()');
is($n1->safe_psql('postgres',
        "SELECT value FROM pgbully.kv WHERE key = 'synced'"),
    'now', 'kv_sync() pulls a missed write straight away');

# ---------------------------------------------------------------------------
# 7. Writes reach the peers only when the leader commits
# ---------------------------------------------------------------------------
sub pushed
{
    my ($key) = @_;
    return $n1->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv WHERE key = '$key'");
}

$n2->safe_psql('postgres',
    "BEGIN; SELECT pgbully.kv_put('ghost', 'x'); ROLLBACK;");
is(pushed('ghost'), '0', 'a rolled-back write is not pushed');

$n2->safe_psql('postgres', q{
    BEGIN;
    SELECT pgbully.kv_put('kept', '1');
    SAVEPOINT s;
    SELECT pgbully.kv_put('dropped', '1');
    ROLLBACK TO s;
    COMMIT;
});
is(pushed('kept'), '1', 'a committed write is pushed');
is(pushed('dropped'), '0', 'but not one rolled back to a savepoint');

my $bg = $n2->background_psql('postgres');
$bg->query_safe("BEGIN");
$bg->query_safe("SELECT pgbully.kv_put('late', '1')");
is(pushed('late'), '0', 'an open transaction has pushed nothing');
$bg->query_safe("COMMIT");
is(pushed('late'), '1', 'and pushes the write when it commits');
$bg->quit;

my ($rc, $out, $err) = $n2->psql('postgres', q{
    BEGIN;
    SELECT pgbully.kv_put('prepared', '1');
    PREPARE TRANSACTION 'kv';
});
like($err, qr/cannot PREPARE a transaction that has written/,
    'PREPARE TRANSACTION is refused after a write');
is($n2->safe_psql('postgres', 'SELECT count(*) FROM pg_prepared_xacts'),
    '0', 'and nothing is left prepared');
is(rows_of($n1), rows_of($n2), 'both nodes hold the same rows');

# ---------------------------------------------------------------------------
# 8. endpoint_hashkv tells whether two nodes hold the same store
# ---------------------------------------------------------------------------
my $hash_sql = 'SELECT hash FROM pgbully.endpoint_hashkv';
my $h = $n2->safe_psql('postgres', $hash_sql);
like($h, qr/^[0-9a-f]{32}$/, 'endpoint_hashkv reports an MD5 hash');
is($n1->safe_psql('postgres', $hash_sql), $h, 'and the same one on both nodes');
push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('diverge', '1')");
isnt($n1->safe_psql('postgres', $hash_sql), $n2->safe_psql('postgres', $hash_sql),
    'a follower that missed a write reports a different hash');
push_resume($n1);
$n1->safe_psql('postgres', 'SELECT pgbully.kv_sync()');
is($n1->safe_psql('postgres', $hash_sql), $n2->safe_psql('postgres', $hash_sql),
    'and the same again once it has caught up');
is($n1->safe_psql('postgres',
        'SELECT total_key FROM pgbully.snapshot_status'),
    $n1->safe_psql('postgres',
        'SELECT count(*) FROM pgbully.kv WHERE NOT deleted'),
    'snapshot_status counts the live keys');
is($n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.watch_status'),
    '0', 'watch_status is empty');

$_->stop('immediate') for @nodes;

done_testing();
