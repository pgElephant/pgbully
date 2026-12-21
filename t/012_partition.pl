# 012_partition.pl - writes on both sides of a partition, then the heal.
#
# Three nodes.  A partition is made by pointing each side's pgbully.nodes at
# a port nobody listens on for the nodes across it, and reloading; the heal
# puts the real addresses back.  Both sides elect a leader and write to the
# key/value store and the log.  Once the partition heals, every node must
# hold the same rows and entries:
#
#   - in the store, the side whose writes carry the higher term wins: rows
#     the other side wrote at the same versions are replaced;
#   - in the log, an entry a majority committed is kept over one that only a
#     minority held, whatever their terms, and no node ever marks a
#     minority's entry committed.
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
    foreach (1 .. 150)            # ~30s at 200ms
    {
        $got = $node->safe_psql('postgres', $query);
        return 1 if $got eq "$want";
        usleep(200_000);
    }
    diag("$label: expected '$want', last saw '$got'");
    return 0;
}

for my $i (0 .. 2)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbsplit$i");
    $node->init;
    push @nodes, $node;
    push @ports, $node->port;
}
my $dead = PostgreSQL::Test::Cluster::get_free_port();

# The pgbully.nodes value a node uses when it can reach the nodes in @reach.
sub nodes_value
{
    my @reach = @_;
    my %ok = map { $_ => 1 } @reach;
    return join(', ',
        map {
            my $port = $ok{$_} ? $ports[$_] : $dead;
            ($_ + 1) . ": host=127.0.0.1 port=$port dbname=postgres user=$ENV{USER}"
        } (0 .. 2));
}

# Give each side its view of the cluster: @$sides is a list of node index
# lists, each node reaching only the nodes on its own side.
sub split_into
{
    my @sides = @_;
    foreach my $side (@sides)
    {
        foreach my $i (@$side)
        {
            my $value = nodes_value(@$side);
            $nodes[$i]->safe_psql('postgres',
                "ALTER SYSTEM SET pgbully.nodes = '$value'");
            $nodes[$i]->safe_psql('postgres', 'SELECT pg_reload_conf()');
        }
    }
}

sub heal
{
    split_into([ 0, 1, 2 ]);
}

for my $i (0 .. 2)
{
    my $id = $i + 1;
    my $value = nodes_value(0, 1, 2);
    $nodes[$i]->append_conf('postgresql.conf', <<"EOC");
listen_addresses = '127.0.0.1'
shared_preload_libraries = 'pgbully'
pgbully.node_id = $id
pgbully.nodes = '$value'
pgbully.heartbeat_interval = '200ms'
pgbully.election_timeout = '1500ms'
pgbully.connect_timeout = '1s'
pgbully.kv_write_timeout = '500ms'
EOC
}

$_->start for @nodes;
$_->safe_psql('postgres', 'CREATE EXTENSION pgbully') for @nodes;

my ($n1, $n2, $n3) = @nodes;

# The live rows a node holds, and its log, as text to compare.
sub rows_of
{
    my ($node) = @_;
    return $node->safe_psql('postgres',
        "SELECT coalesce(string_agg(key || '=' || value, ',' ORDER BY key), '')"
      . "  FROM pgbully.kv WHERE NOT deleted");
}

sub log_of
{
    my ($node) = @_;
    return $node->safe_psql('postgres',
        "SELECT coalesce(string_agg(log_index || ':' || data"
      . "       || CASE WHEN committed THEN '*' ELSE '' END, ','"
      . "       ORDER BY log_index), '') FROM pgbully.log");
}

sub agree_on_leader
{
    my ($id, $label) = @_;
    my $ok = 1;
    foreach my $node (@nodes)
    {
        $ok &&= wait_for($node, 'SELECT pgbully.get_leader()', $id, $label);
    }
    return $ok;
}

ok(agree_on_leader(3, 'initial'), 'node 3 leads all three');

is($n3->safe_psql('postgres', "SELECT pgbully.kv_put('base', '0')"),
    't', 'a write before the partition reaches a majority');
is($n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('e1')"),
    't', 'so does a log entry');
ok(wait_for($n1, "SELECT pgbully.kv_get('base')", '0', 'base'),
    'the write reached node 1');

# ---------------------------------------------------------------------------
# 1. {3} | {1, 2}: the old leader is cut off on its own
# ---------------------------------------------------------------------------
split_into([2], [ 0, 1 ]);

ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'majority leader'),
    'node 2 leads the majority side');
is($n3->safe_psql('postgres', 'SELECT pgbully.is_leader()'),
    't', 'node 3 still leads its own side');

# The minority side: stored there, but no majority confirms them.
is($n3->safe_psql('postgres',
        "SELECT coalesce(pgbully.kv_put('k', 'minority')::text, 'null')"),
    'null', 'a write on the minority side is not confirmed');
$n3->safe_psql('postgres', "SELECT pgbully.kv_put('only3', 'x')");
is($n3->safe_psql('postgres',
        "SELECT coalesce(pgbully.replicate_entry('m1')::text, 'null')"),
    'null', 'nor is a log entry');

# The majority side, at the same versions and log index.
is($n2->safe_psql('postgres', "SELECT pgbully.kv_put('k', 'majority')"),
    't', 'a write on the majority side is confirmed');
is($n2->safe_psql('postgres', "SELECT pgbully.kv_put('only2', 'y')"),
    't', 'and another');
is($n2->safe_psql('postgres', "SELECT pgbully.replicate_entry('M1')"),
    't', 'and a log entry is committed');

my $at = "SELECT version || '/' || term FROM pgbully.kv WHERE key = 'k'";
my ($v3, $t3) = split m{/}, $n3->safe_psql('postgres', $at);
my ($v2, $t2) = split m{/}, $n2->safe_psql('postgres', $at);
is($v3, $v2, 'both sides wrote key k at the same version');
cmp_ok($t2, '>', $t3, 'the majority side wrote it at the higher term');

heal();

ok(agree_on_leader(3, 'after heal'), 'node 3 leads again after the heal');

# The store: the majority side's rows win everywhere, node 3's are replaced.
my $want = 'base=0,k=majority,only2=y';
foreach my $i (0 .. 2)
{
    my $node = $nodes[$i];
    ok(wait_for($node,
            "SELECT pgbully.kv_sync() IS NOT NULL;"
          . " SELECT coalesce(string_agg(key || '=' || value, ',' ORDER BY key), '')"
          . "   FROM pgbully.kv WHERE NOT deleted",
            "t\n$want", "store on node " . ($i + 1)),
        'node ' . ($i + 1) . ' holds the higher-term side\'s rows');
}
is($n3->safe_psql('postgres', "SELECT pgbully.kv_get('k')"),
    'majority', 'the leader reads the winning value');
is($n1->safe_psql('postgres', "SELECT coalesce(pgbully.kv_get('only3'), 'gone')"),
    'gone', 'the losing side\'s own key is gone everywhere');
my @hash = map { $_->safe_psql('postgres', 'SELECT hash FROM pgbully.endpoint_hashkv') } @nodes;
ok($hash[0] eq $hash[1] && $hash[1] eq $hash[2],
    'endpoint_hashkv is the same on every node');

# The leader keeps writing after the heal, and everyone gets it.
is($n3->safe_psql('postgres', "SELECT pgbully.kv_put('after', 'z')"),
    't', 'the leader writes after the heal');
foreach my $node ($n1, $n2)
{
    ok(wait_for($node, "SELECT pgbully.kv_get('after')", 'z', 'after'),
        'the write reaches node ' . ($node == $n1 ? 1 : 2));
}
is(rows_of($n1), rows_of($n3), 'node 1 matches the leader');
is(rows_of($n2), rows_of($n3), 'node 2 matches the leader');

# The log: the committed entry M1 wins at index 2; m1 is gone and was never
# committed anywhere.
is($n3->safe_psql('postgres', 'SELECT pgbully.log_sync_with_leader()'),
    't', 'the leader pulls from its peers');
is($n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('e3')"),
    't', 'the leader appends after the heal');
foreach my $node ($n1, $n2)
{
    $node->safe_psql('postgres', 'SELECT pgbully.log_sync_with_leader()');
}
foreach my $i (0 .. 2)
{
    is(log_of($nodes[$i]), '1:e1*,2:M1*,3:e3*',
        'node ' . ($i + 1) . ' holds the committed entries');
}

# ---------------------------------------------------------------------------
# 2. {1} | {2, 3}: a follower cut off alone runs ahead in term
# ---------------------------------------------------------------------------
# Node 1 elects itself on its own side at a newer term than the majority's
# leader and appends there.  Its entry has the higher term, but only node 1
# holds it, so the majority's committed entry at the same index must win.
split_into([0], [ 1, 2 ]);

ok(wait_for($n1, 'SELECT pgbully.is_leader()', 't', 'isolated leader'),
    'node 1 leads its own side');
is($n3->safe_psql('postgres', 'SELECT pgbully.is_leader()'),
    't', 'node 3 still leads the majority');
cmp_ok($n1->safe_psql('postgres', 'SELECT pgbully.term()'), '>',
    $n3->safe_psql('postgres', 'SELECT pgbully.term()'),
    'node 1 is at the newer term');

is($n1->safe_psql('postgres',
        "SELECT coalesce(pgbully.replicate_entry('iso')::text, 'null')"),
    'null', 'the isolated node\'s entry is not committed');
$n1->safe_psql('postgres', "SELECT pgbully.kv_put('k', 'isolated')");
is($n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('maj')"),
    't', 'the majority commits its entry at the same index');
$n3->safe_psql('postgres', "SELECT pgbully.kv_put('k', 'majority2')");

heal();

ok(agree_on_leader(3, 'second heal'), 'node 3 leads after the second heal');

is($n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('e5')"),
    't', 'the leader appends after the second heal');
foreach my $node ($n1, $n2)
{
    $node->safe_psql('postgres', 'SELECT pgbully.log_sync_with_leader()');
}
foreach my $i (0 .. 2)
{
    is(log_of($nodes[$i]), '1:e1*,2:M1*,3:e3*,4:maj*,5:e5*',
        'node ' . ($i + 1) . ' keeps the committed entry over the higher-term one');
}

# The store converges too, whichever side's rows win; see split-brain.md for
# which one does.
my $same = 0;
foreach (1 .. 150)
{
    $_->safe_psql('postgres', 'SELECT pgbully.kv_sync()') for ($n1, $n2);
    my @rows = map { rows_of($_) } @nodes;
    if ($rows[0] eq $rows[1] && $rows[1] eq $rows[2])
    {
        $same = 1;
        last;
    }
    usleep(200_000);
}
ok($same, 'all three nodes hold the same rows after the second heal')
  or diag(join("\n", map { rows_of($_) } @nodes));

$_->stop('immediate') for @nodes;

done_testing();
