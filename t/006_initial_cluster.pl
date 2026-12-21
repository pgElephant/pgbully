# 006_initial_cluster.pl - named members and joining a running cluster.
#
# A cluster configured with pgbully.name and pgbully.initial_cluster instead
# of pgbully.node_id and pgbully.nodes, keeping its files in pgbully.data_dir,
# and a fourth node that joins it with initial_cluster_state = 'existing':
# it must wait for the leader to add it instead of electing itself, and then
# sync from the cluster.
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

sub log_has
{
    my ($node, $re) = @_;
    return slurp_file($node->logfile) =~ /$re/;
}

for my $i (0 .. 3)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbi$i");
    $node->init;
    push @nodes, $node;
    push @ports, $node->port;
}

sub member
{
    my ($i) = @_;
    return "db$i=host=127.0.0.1 port=$ports[$i - 1] dbname=postgres user=$ENV{USER}";
}

# Nodes 1-3 number their members by position; node 4 gives explicit ids.
my $initial = join(', ', map { member($_) } 1 .. 3);
my $joining = join(', ', map { "$_:" . member($_) } 1 .. 4);
my $node4_dir = $nodes[3]->basedir . '/pgbully_files';

my %extra = (
    0 => "pgbully.data_dir = 'pgbully_state'\npgbully.log_level = 'debug'\n",
    1 => "pgbully.data_dir = 'pgbully_state'\npgbully.log_level = 'warn'\n",
    2 => "pgbully.data_dir = 'pgbully_state'\n",
    3 => "pgbully.data_dir = '$node4_dir'\npgbully.initial_cluster_state = 'existing'\n",
);

for my $i (0 .. 3)
{
    my $id = $i + 1;
    my $cluster = $i == 3 ? $joining : $initial;
    $nodes[$i]->append_conf('postgresql.conf', <<"EOC" . $extra{$i});
listen_addresses = '127.0.0.1'
shared_preload_libraries = 'pgbully'
pgbully.name = 'db$id'
pgbully.initial_cluster = '$cluster'
pgbully.heartbeat_interval = '300ms'
pgbully.election_timeout = '1500ms'
pgbully.connect_timeout = '1s'
EOC
}

my ($n1, $n2, $n3, $n4) = @nodes;

$_->start for $n1, $n2, $n3;
$_->safe_psql('postgres', 'CREATE EXTENSION pgbully') for $n1, $n2, $n3;

# ---------------------------------------------------------------------------
# 1. Names map to ids by position in pgbully.initial_cluster
# ---------------------------------------------------------------------------
is(join(',', map { $_->safe_psql('postgres', 'SELECT pgbully.node_id()') } $n1, $n2, $n3),
    '1,2,3', 'each node finds its id from pgbully.name');
ok(wait_for($_, 'SELECT pgbully.leader()', '3', 'initial'),
    'db3, the last member listed, leads on node '
      . $_->safe_psql('postgres', 'SELECT pgbully.node_id()'))
  for $n1, $n2, $n3;
is($n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.get_nodes()'),
    '3', 'the membership comes from pgbully.initial_cluster');

$n3->safe_psql('postgres', "SELECT pgbully.kv_put('app/mode', 'active')");

# ---------------------------------------------------------------------------
# 2. A node joining with initial_cluster_state = 'existing' waits
# ---------------------------------------------------------------------------
$n4->start;
$n4->safe_psql('postgres', 'CREATE EXTENSION pgbully');
is($n4->safe_psql('postgres', 'SELECT pgbully.node_id()'), '4',
    'the joining node takes its explicit id');

sleep(3);
is($n4->safe_psql('postgres', 'SELECT pgbully.is_leader()'), 'f',
    'the joining node does not elect itself, though it has the highest id');
is($n4->safe_psql('postgres', 'SELECT pgbully.state()'), 'follower',
    'it stays a follower');
is(join(',', map { $_->safe_psql('postgres', 'SELECT pgbully.leader()') } $n1, $n2, $n3),
    '3,3,3', 'and the cluster keeps its leader');
ok(log_has($n4, qr/joining an existing cluster/),
    'the joining node says what it is waiting for');

# ---------------------------------------------------------------------------
# 3. Once the leader adds it, it joins and syncs
# ---------------------------------------------------------------------------
is($n3->safe_psql('postgres', "SELECT pgbully.add_node(4, '127.0.0.1', $ports[3])"),
    't', 'the leader adds node 4');

my $all = join(',', 1 .. 4);
ok(wait_for($_, 'SELECT string_agg(node_id::text, $$,$$ ORDER BY node_id) FROM pgbully.get_nodes()',
        $all, 'membership'),
    'node ' . $_->safe_psql('postgres', 'SELECT pgbully.node_id()') . ' lists all four')
  for @nodes;
ok(wait_for($_, 'SELECT pgbully.leader()', '4', 'node 4 takes over'),
    'node 4, now a member, leads on node '
      . $_->safe_psql('postgres', 'SELECT pgbully.node_id()'))
  for @nodes;
ok(wait_for($n4, "SELECT pgbully.kv_get('app/mode')", 'active', 'synced'),
    'the joined node holds the data written before it joined');

# ---------------------------------------------------------------------------
# 4. pgbully.data_dir holds pgBully's files
# ---------------------------------------------------------------------------
my $state = $n3->data_dir . '/pgbully_state';
ok(-f "$state/pgbully.members", 'a relative pgbully.data_dir holds pgbully.members');
ok(-f "$state/pgbully.term", 'and pgbully.term');
ok(!-e $n3->data_dir . '/pgbully.members', 'nothing is left in the data directory');
ok(-f "$node4_dir/pgbully.members", 'an absolute pgbully.data_dir is created and used');

# A restarted node that has joined is an ordinary member: it reads its list
# back and takes part again.
$n4->restart;
ok(wait_for($n4, 'SELECT pgbully.is_leader()', 't', 'restart'),
    'after a restart the joined node takes part, and leads again');
is($n4->safe_psql('postgres', 'SELECT count(*) FROM pgbully.get_nodes()'),
    '4', 'with the membership it saved');

# ---------------------------------------------------------------------------
# 5. pgbully.log_level
# ---------------------------------------------------------------------------
ok(log_has($n1, qr/pgbully: state=/), "log_level = 'debug' logs every worker cycle");
ok(!log_has($n2, qr/starting election|loaded \d+ cluster node/),
    "log_level = 'warn' drops routine messages");
ok(log_has($n3, qr/loaded \d+ cluster node/), "the default 'info' keeps them");

# ---------------------------------------------------------------------------
# 6. Invalid settings are refused
# ---------------------------------------------------------------------------
my ($rc, $out, $err) = $n1->psql('postgres',
    "ALTER SYSTEM SET pgbully.initial_cluster = '1:a=host=x, b=host=y'");
like($err, qr/every initial_cluster entry has an id or none/,
    'mixing explicit and positional ids is refused');
($rc, $out, $err) = $n1->psql('postgres',
    "ALTER SYSTEM SET pgbully.initial_cluster = 'a=host=x, a=host=y'");
like($err, qr/duplicate member name/, 'a duplicate name is refused');
($rc, $out, $err) = $n1->psql('postgres',
    "ALTER SYSTEM SET pgbully.initial_cluster_state = 'maybe'");
isnt($rc, 0, 'an unknown initial_cluster_state is refused');

$_->stop for @nodes;

done_testing();
