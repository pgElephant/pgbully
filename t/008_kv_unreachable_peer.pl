# 008_kv_unreachable_peer.pl - key/value writes with a peer that hangs.
#
# A peer that cannot be reached must not make a commit wait once for every
# row the transaction wrote.  The leader contacts each peer at most once per
# commit, bounds the whole push by a deadline, and sends the rows to a peer in
# batches rather than one call each.  kv_put() likewise stops trying a peer
# for the rest of the transaction once it could not be reached.
#
# The unreachable peer is a socket that this script listens on and never
# answers: a connection to it hangs until pgbully.connect_timeout, as one to
# a host that has dropped off the network would.  A stopped server would
# refuse at once and prove nothing.
#
# Run with:  make installcheck   (requires the IPC::Run perl module)

use strict;
use warnings;

use IO::Socket::INET;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep time);

sub wait_for
{
    my ($node, $query, $want, $label) = @_;
    my $got = '';
    foreach (1 .. 150)            # ~30s at 200ms
    {
        $got = $node->safe_psql('postgres', $query);
        return 1 if $got eq "$want";
        usleep(200_000);
    }
    diag("$label: expected '$want', last saw '$got'");
    return 0;
}

# Node 1 is the black hole: it accepts a TCP connection and never says a word.
my $hole = IO::Socket::INET->new(
    LocalAddr => '127.0.0.1',
    LocalPort => 0,
    Proto     => 'tcp',
    Listen    => 1,
    ReuseAddr => 1) or die "cannot listen: $!";
my $hole_port = $hole->sockport;

my @nodes;
for my $i (0 .. 1)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbunreach$i");
    $node->init;
    push @nodes, $node;
}
my ($n2, $n3) = @nodes;

my $membership = join(', ',
    "1: host=127.0.0.1 port=$hole_port dbname=postgres user=$ENV{USER}",
    map { ($_ + 2) . ": host=127.0.0.1 port=" . $nodes[$_]->port
          . " dbname=postgres user=$ENV{USER}" } (0 .. 1));

# Every round of heartbeats waits out a connection attempt to node 1, so the
# election timeout is generous.
for my $i (0 .. 1)
{
    my $id = $i + 2;
    $nodes[$i]->append_conf('postgresql.conf', <<"EOC");
listen_addresses = '127.0.0.1'
shared_preload_libraries = 'pgbully'
pgbully.node_id = $id
pgbully.nodes = '$membership'
pgbully.heartbeat_interval = '500ms'
pgbully.election_timeout = '10s'
pgbully.connect_timeout = '1s'
EOC
}

$_->start for @nodes;
$_->safe_psql('postgres', 'CREATE EXTENSION pgbully') for @nodes;

ok(wait_for($n3, 'SELECT pgbully.is_leader()', 't', 'initial'),
    'node 3 leads');
ok(wait_for($n2, 'SELECT pgbully.get_leader()', '3', 'initial'),
    'node 2 follows it');

my $rows = 20;

sub puts
{
    my ($prefix) = @_;
    return join('',
        map { "SELECT pgbully.kv_put('$prefix$_', 'v$_');\n" } (1 .. $rows));
}

sub count_on
{
    my ($node, $prefix) = @_;
    return $node->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv WHERE key LIKE '$prefix%' AND NOT deleted");
}

# libpq waits at least two seconds for a connection, so each attempt on the
# black hole costs that much.  Before the fix the commit paid it once per row.

# ---------------------------------------------------------------------------
# 1. The commit's push contacts an unreachable peer once, not once per row
# ---------------------------------------------------------------------------
# kv_write_timeout = 0 leaves kv_put() not waiting for the peers, so all of
# the time is the commit's.
my $t0 = time();
$n3->safe_psql('postgres',
    "SET pgbully.kv_write_timeout = 0;\nBEGIN;\n" . puts('a') . "COMMIT;");
my $took = time() - $t0;
note(sprintf("commit took %.1fs", $took));
cmp_ok($took, '<', 8,
    "a commit of $rows writes with one peer hanging stays bounded");
is(count_on($n2, 'a'), $rows, 'and the reachable peer got every row');

# ---------------------------------------------------------------------------
# 2. kv_put() stops trying a peer it could not reach, and so does the commit
# ---------------------------------------------------------------------------
$t0 = time();
my $res = $n3->safe_psql('postgres',
    "BEGIN;\n"
  . "CREATE TEMP TABLE r AS SELECT pgbully.kv_put('b0', 'v0') AS ok;\n"
  . join('', map { "INSERT INTO r SELECT pgbully.kv_put('b$_', 'v$_');\n" } (1 .. $rows))
  . "SELECT count(*) FILTER (WHERE ok) FROM r;\n"
  . "COMMIT;");
$took = time() - $t0;
note(sprintf("transaction took %.1fs", $took));
is($res, $rows + 1, 'every kv_put() is confirmed by a majority');
cmp_ok($took, '<', 8,
    "a transaction of " . ($rows + 1) . " confirmed writes with one peer hanging stays bounded");
is(count_on($n2, 'b'), $rows + 1, 'and the reachable peer got every row');

# ---------------------------------------------------------------------------
# 3. Rows a failed push did not deliver are pulled by catch-up
# ---------------------------------------------------------------------------
my $row_args = 'text, text, boolean, bigint, bigint, integer';
$n2->safe_psql('postgres',
    "ALTER FUNCTION pgbully.rpc_kv_apply($row_args) RENAME TO rpc_kv_apply_off");
$n3->safe_psql('postgres',
    "SET pgbully.kv_write_timeout = 0;\nBEGIN;\n" . puts('c') . "COMMIT;");
$n2->safe_psql('postgres',
    "ALTER FUNCTION pgbully.rpc_kv_apply_off($row_args) RENAME TO rpc_kv_apply");
is(count_on($n2, 'c'), '0', 'a failed push delivers none of the batch');
$n2->safe_psql('postgres', 'SELECT pgbully.kv_sync()');
is(count_on($n2, 'c'), $rows, 'and catching up pulls every row of it');

# A rolled-back transaction's discards reach the reachable peer in a batch.
$n3->safe_psql('postgres',
    "BEGIN;\n" . puts('d') . "ROLLBACK;");
is($n2->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv_pending WHERE key LIKE 'd%'"),
    '0', 'a rollback discards every held row on the reachable peer');

$_->stop('immediate') for @nodes;
close($hole);

done_testing();
