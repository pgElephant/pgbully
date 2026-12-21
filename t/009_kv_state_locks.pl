# 009_kv_state_locks.pl - key/value writes do not queue on pgbully.kv_state.
#
# pgbully.kv_state is a single row.  Locking it in every writing transaction
# would serialize the leader's writers and, on a follower, let an idle
# transaction that caught up block every push from the leader.  This test
# holds such transactions open and checks that the others still go through,
# and that the marks the row keeps still survive a restart.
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

my $row_args = 'text, text, boolean, bigint, bigint, integer';

sub push_block
{
    $_[0]->safe_psql('postgres',
        "ALTER FUNCTION pgbully.rpc_kv_apply($row_args) RENAME TO rpc_kv_apply_off");
}

sub push_resume
{
    $_[0]->safe_psql('postgres',
        "ALTER FUNCTION pgbully.rpc_kv_apply_off($row_args) RENAME TO rpc_kv_apply");
}

for my $i (0 .. 1)
{
    my $node = PostgreSQL::Test::Cluster->new("pgblock$i");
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

# The outcome recorded for the latest command on $key, on the leader.
sub outcome_of
{
    my ($key) = @_;
    return $n2->safe_psql('postgres', qq{
        SELECT status || '|' || coalesce(acked::text, '') || '|'
               || coalesce(needed::text, '')
        FROM pgbully.get_command_status()
        WHERE key = '$key' ORDER BY command_id DESC LIMIT 1});
}

# ---------------------------------------------------------------------------
# 1. Two open writing transactions on the leader do not block each other
# ---------------------------------------------------------------------------
my $bg = $n2->background_psql('postgres');
$bg->query_safe('BEGIN');
is($bg->query_safe("SELECT pgbully.kv_put('c1', 'x')"), 't',
    'a write in an open transaction is confirmed');

my ($rc, $out, $err) = $n2->psql('postgres', q{
    SET statement_timeout = '5s';
    SELECT pgbully.kv_put('c2', 'y')});
is($rc, 0, 'a second writer is not blocked by the open one') or diag($err);
is($out, 't', 'and its write is confirmed');

# And the other way round: the open transaction writes again after it.
is($bg->query_safe("SELECT pgbully.kv_put('c3', 'z')"), 't',
    'the open transaction can still write');
$bg->query_safe('COMMIT');
$bg->quit;
is($n1->safe_psql('postgres',
        "SELECT string_agg(key || '=' || value, ',' ORDER BY key) FROM pgbully.kv"
      . " WHERE key IN ('c1', 'c2', 'c3')"),
    'c1=x,c2=y,c3=z', 'all three writes reach the follower');

# ---------------------------------------------------------------------------
# 2. A follower with an idle transaction that caught up still takes pushes
# ---------------------------------------------------------------------------
push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('behind', '1')");
push_resume($n1);
usleep(600_000);    # let a heartbeat tell the follower it is behind

my $idle = $n1->background_psql('postgres');
$idle->query_safe('BEGIN');
is($idle->query_safe("SELECT pgbully.kv_get('behind')"), '1',
    'a read on the follower catches up');
# $idle now sits idle in its transaction.

$n2->safe_psql('postgres', "SELECT pgbully.kv_put('during', '2')");
is($n1->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv WHERE key = 'during'"),
    '1', 'the follower applies a push while the reader is idle in transaction');
is(outcome_of('during'), 'applied|2|2',
    'and the leader records it applied on both nodes');
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('during2', '3')");
is($n1->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv WHERE key = 'during2'"),
    '1', 'and the next one too');
$idle->query_safe('COMMIT');
$idle->quit;

# ---------------------------------------------------------------------------
# 3. The marks still survive a restart
# ---------------------------------------------------------------------------
# The follower's contiguous mark is persisted, so a restart does not make it
# fetch everything again.  While the reader above held the row, the pushes
# left the mark to be persisted by a later write; this is that write.
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('after', '4')");
my $synced = $n1->safe_psql('postgres', 'SELECT synced FROM pgbully.kv_state');
my $version = $n2->safe_psql('postgres',
    'SELECT last_applied_index FROM pgbully.kv_get_stats()');
is($synced, $version, 'the follower has persisted that it holds every version');
$n1->restart;
ok(wait_for($n1, 'SELECT pgbully.get_leader()', '2', 'after follower restart'),
    'the restarted follower finds the leader');
is($n1->safe_psql('postgres', 'SELECT synced FROM pgbully.kv_state'),
    $synced, 'and still has the mark after its restart');

# Rows that go away take their versions with them, so the high-water mark has
# to be recorded when they do: by a compaction and by a local delete.
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('t1', 'x')");
$n2->safe_psql('postgres', "SELECT pgbully.kv_delete('t1')");
my $tomb = $n2->safe_psql('postgres',
    "SELECT version FROM pgbully.kv WHERE key = 't1'");
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('t2', 'x')");
$n2->safe_psql('postgres', 'SELECT pgbully.kv_compact()');
is($n2->safe_psql('postgres', "SELECT count(*) FROM pgbully.kv WHERE key = 't1'"),
    '0', 'compaction drops the tombstone');
cmp_ok($n2->safe_psql('postgres', 'SELECT high_water FROM pgbully.kv_state'),
    '>=', $tomb, 'and records its version as the high-water mark');

$n2->safe_psql('postgres', "SELECT pgbully.kv_put('t3', 'x')");
my $last = $n2->safe_psql('postgres',
    "SELECT version FROM pgbully.kv WHERE key = 't3'");
$n2->safe_psql('postgres', "SELECT pgbully.kv_delete_local('t3')");
cmp_ok($n2->safe_psql('postgres', 'SELECT high_water FROM pgbully.kv_state'),
    '>=', $last, 'a local delete of the newest row records its version too');

$n2->restart;
ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'after leader restart'),
    'node 2 leads again after its restart');
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('t4', 'x')");
cmp_ok($n2->safe_psql('postgres',
        "SELECT version FROM pgbully.kv WHERE key = 't4'"),
    '>', $last, 'the first write after the restart takes a higher version');

$_->stop('immediate') for @nodes;

done_testing();
