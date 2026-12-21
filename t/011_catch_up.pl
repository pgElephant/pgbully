# 011_catch_up.pl - the marks that say how far a node has caught up.
#
# Every node keeps, in shared memory, how far its key/value store and log
# reach: the highest version it holds, the version below which it holds
# everything, the last reset.  Reads on a follower compare those with what
# the leader advertises and catch up when behind.  Shared memory is not
# transactional, so these marks must move only with what is committed, and
# must only ever move forwards.  This test checks the cases where they did
# not.
#
# Pushes are made to fail by renaming the RPC on the follower, as in
# 003_kv_replication.pl.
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

sub rpc_block
{
    my ($node, $fn, $args) = @_;
    $node->safe_psql('postgres',
        "ALTER FUNCTION pgbully.$fn($args) RENAME TO ${fn}_off");
}

sub rpc_resume
{
    my ($node, $fn, $args) = @_;
    $node->safe_psql('postgres',
        "ALTER FUNCTION pgbully.${fn}_off($args) RENAME TO $fn");
}

my $row_args = 'text, text, boolean, bigint, bigint, integer';
my $log_args = 'bigint, bigint, text, bigint, bigint, integer';

for my $i (0 .. 1)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbcu$i");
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

# ---------------------------------------------------------------------------
# 1. A read whose transaction rolls back does not leave the follower behind
# ---------------------------------------------------------------------------
# A read in READ COMMITTED that has written nothing catches up in a
# transaction of its own, over a loopback connection; any other read catches
# up in its own transaction.  Both must survive the reader rolling back.

# Make the follower miss one key/value write, and let a heartbeat (200ms)
# tell it that it is behind.
sub miss_write
{
    my ($key, $value) = @_;
    rpc_block($n1, 'rpc_kv_apply', $row_args);
    $n2->safe_psql('postgres', "SELECT pgbully.kv_put('$key', '$value')");
    rpc_resume($n1, 'rpc_kv_apply', $row_args);
    usleep(600_000);
}

sub miss_entry
{
    my ($data) = @_;
    rpc_block($n1, 'rpc_log_apply', $log_args);
    $n2->psql('postgres', "SELECT pgbully.replicate_entry('$data')");
    rpc_resume($n1, 'rpc_log_apply', $log_args);
    usleep(600_000);
}

my @cases = (
    [ 'a', 'BEGIN',                                   'ROLLBACK',    'a rolled-back read' ],
    [ 'b', 'BEGIN ISOLATION LEVEL REPEATABLE READ',   'ROLLBACK',    'a rolled-back repeatable-read read' ],
    [ 'c', 'BEGIN ISOLATION LEVEL REPEATABLE READ; SAVEPOINT s',
      'ROLLBACK TO s; COMMIT', 'a repeatable-read read rolled back to a savepoint' ],
    [ 'd', 'BEGIN; CREATE TEMP TABLE w ()', 'ROLLBACK',
      'a rolled-back read in a transaction that has written' ],
);

foreach my $case (@cases)
{
    my ($key, $begin, $end, $what) = @$case;

    miss_write($key, "v$key");
    is($n1->safe_psql('postgres',
            "$begin; SELECT pgbully.kv_get('$key'); $end;"),
        "v$key", "$what catches up");
    is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('$key')"),
        "v$key", "the follower still has the row after $what");
    is($n1->safe_psql('postgres', "SELECT value FROM pgbully.kv WHERE key = '$key'"),
        "v$key", "and it is in the follower's table");
}

# kv_sync() itself, in a transaction that rolls back.
miss_write('e', 've');
$n1->safe_psql('postgres', 'BEGIN; SELECT pgbully.kv_sync(); ROLLBACK;');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('e')"),
    've', 'a rolled-back kv_sync() does not leave the follower behind');

# The log behaves the same way.
my $idx = 0;
foreach my $case (@cases[0 .. 2])
{
    my (undef, $begin, $end, $what) = @$case;

    $idx++;
    miss_entry("e$idx");
    is($n1->safe_psql('postgres',
            "$begin; SELECT pgbully.log_get_entry($idx); $end;"),
        "e$idx", "$what of the log catches up");
    is($n1->safe_psql('postgres', "SELECT pgbully.log_get_entry($idx)"),
        "e$idx", "the follower still has the entry after $what");
    is($n1->safe_psql('postgres',
            "SELECT data FROM pgbully.log WHERE log_index = $idx"),
        "e$idx", "and it is in the follower's log");
}

$_->stop('immediate') for @nodes;

done_testing();
