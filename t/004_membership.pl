# 004_membership.pl - leader-owned, persisted cluster membership.
#
# add_node() and remove_node() run on the leader only.  The leader pushes
# each new list to the members and confirms it once a majority holds it; a
# member that was down picks the list up from the leader's heartbeats when it
# comes back; and the list survives a restart, pgbully.nodes only seeding the
# one a node starts with.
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

# Membership as get_nodes() reports it, and as get_nodes_from_raft() does.
my $nodes_sql = <<'SQL';
SELECT string_agg(node_id || '@' || address || ':' || port, ',' ORDER BY node_id)
FROM pgbully.get_nodes()
SQL
my $json_sql = <<'SQL';
SELECT string_agg((e->>'id') || '@' || (e->>'address'), ',' ORDER BY (e->>'id')::int)
FROM json_array_elements(pgbully.get_nodes_from_raft()::json) e
SQL

sub expected_nodes
{
    return join(',', map { "$_\@127.0.0.1:$ports[$_ - 1]" } @_);
}

# Every running node in @$who reports @ids through both functions.
sub all_agree
{
    my ($who, $label, @ids) = @_;
    my $want = expected_nodes(@ids);
    foreach my $i (@$who)
    {
        ok(wait_for($nodes[$i], $nodes_sql, $want, "$label get_nodes node " . ($i + 1)),
            "$label: node " . ($i + 1) . " lists " . join(',', @ids));
        is($nodes[$i]->safe_psql('postgres', $json_sql), $want,
            "$label: node " . ($i + 1) . " get_nodes_from_raft() agrees");
    }
}

sub conninfo
{
    my ($i) = @_;
    return "$i: host=127.0.0.1 port=$ports[$i - 1] dbname=postgres user=$ENV{USER}";
}

# ---------------------------------------------------------------------------
# Four nodes.  1-3 form the cluster; node 4 is running but not yet a member.
# It lists itself, so it elects itself in a cluster of its own.
# ---------------------------------------------------------------------------
for my $i (0 .. 3)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbm$i");
    $node->init;
    push @nodes, $node;
    push @ports, $node->port;
}

my $three = join(', ', map { conninfo($_) } 1 .. 3);
my $four  = join(', ', map { conninfo($_) } 1 .. 4);

for my $i (0 .. 3)
{
    my $id = $i + 1;
    my $membership = $i == 3 ? $four : $three;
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

my ($n1, $n2, $n3, $n4) = @nodes;

ok(wait_for($n3, 'SELECT pgbully.is_leader()', 't', 'initial'),
    'node 3 leads nodes 1-3');
ok(wait_for($n4, 'SELECT pgbully.is_leader()', 't', 'island'),
    'node 4 leads the cluster it believes in');

# ---------------------------------------------------------------------------
# 1. A node that is not a member cannot take over
# ---------------------------------------------------------------------------
sleep(2);
is(join(',', map { $_->safe_psql('postgres', 'SELECT pgbully.leader()') } $n1, $n2, $n3),
    '3,3,3', 'nodes 1-3 ignore node 4, which is not a member');

# ---------------------------------------------------------------------------
# 2. Membership changes run on the leader only
# ---------------------------------------------------------------------------
my ($rc, $out, $err) = $n1->psql('postgres',
    "SELECT pgbully.add_node(4, '127.0.0.1', $ports[3])");
isnt($rc, 0, 'add_node() is refused on a follower');
like($err, qr/not the leader/, 'the refusal says this node is not the leader');
like($err, qr/Node 3 currently leads/, 'and names the leader');

($rc, $out, $err) = $n2->psql('postgres', 'SELECT pgbully.remove_node(1)');
isnt($rc, 0, 'remove_node() is refused on a follower');
like($err, qr/not the leader/, 'with the same error');

all_agree([0, 1, 2], 'unchanged', 1, 2, 3);

# ---------------------------------------------------------------------------
# 3. On the leader the change reaches every member
# ---------------------------------------------------------------------------
is($n3->safe_psql('postgres', "SELECT pgbully.add_node(4, '127.0.0.1', $ports[3])"),
    't', 'the leader adds node 4 and a majority confirms it');
all_agree([0, 1, 2, 3], 'after add', 1, 2, 3, 4);

ok(wait_for($_, 'SELECT pgbully.leader()', '4', 'node 4 takes over'),
    'node 4, now a member, leads on node ' . $_->safe_psql('postgres', 'SELECT pgbully.node_id()'))
  for @nodes;

# ---------------------------------------------------------------------------
# 4. A member that was down picks up the list when it comes back
# ---------------------------------------------------------------------------
$n1->stop('fast');

is($n4->safe_psql('postgres', 'SELECT pgbully.remove_node(2)'),
    't', 'removing node 2 is confirmed by nodes 3 and 4 while node 1 is down');
all_agree([1, 2, 3], 'after remove', 1, 3, 4);
is($n2->safe_psql('postgres', 'SELECT pgbully.test()'), 'f',
    'node 2 was told it is no longer a member');

$n1->start;
all_agree([0], 'node 1 back', 1, 3, 4);
ok(wait_for($n1, 'SELECT pgbully.leader()', '4', 'node 1 follows'),
    'node 1 follows node 4 again');

# ---------------------------------------------------------------------------
# 5. The membership survives a restart; pgbully.nodes only seeded it
# ---------------------------------------------------------------------------
ok(-f $n3->data_dir . '/pgbully.members', 'the membership is kept in the data directory');

$_->restart for $n3, $n4;
all_agree([0, 2, 3], 'after restart', 1, 3, 4);

# A reload does not bring pgbully.nodes back either.
$n3->reload;
sleep(1);
all_agree([2], 'after reload', 1, 3, 4);

ok(wait_for($_, 'SELECT pgbully.leader()', '4', 'after restart'),
    'node 4 leads after the restart')
  for $n1, $n3, $n4;

# The removed node stays out across a restart of its own.
$n2->restart;
sleep(2);
is($n2->safe_psql('postgres', 'SELECT pgbully.is_leader()'), 'f',
    'the removed node does not lead after a restart');
is(join(',', map { $_->safe_psql('postgres', 'SELECT pgbully.leader()') } $n1, $n3, $n4),
    '4,4,4', 'and the members still follow node 4');

# ---------------------------------------------------------------------------
# 6. Short of a majority the change is not confirmed, but still spreads
# ---------------------------------------------------------------------------
$_->stop('fast') for $n1, $n3;

my $unused = PostgreSQL::Test::Cluster::get_free_port();
($rc, $out, $err) = $n4->psql('postgres',
    "SELECT pgbully.add_node(9, '127.0.0.1', $unused)");
is($out, 'f', 'add_node() returns false when only the leader holds the list');
like($err, qr/short of a majority/, 'and warns why');
is($n4->safe_psql('postgres', <<'SQL'),
SELECT status FROM pgbully.get_command_status()
WHERE command_type = 'add_node' AND node_id = 9
SQL
    'proposed', 'the command is listed as proposed');

$_->start for $n1, $n3;
my $with9 = expected_nodes(1, 3, 4) . ",9\@127.0.0.1:$unused";
ok(wait_for($_, $nodes_sql, $with9, 'node 9 spreads'),
    'node ' . $_->safe_psql('postgres', 'SELECT pgbully.node_id()')
      . ' picks up the unconfirmed change')
  for $n1, $n3;

ok(wait_for($n4, 'SELECT pgbully.is_leader()', 't', 'still leader'),
    'node 4 still leads');
is($n4->safe_psql('postgres', 'SELECT pgbully.remove_node(9)'),
    't', 'with the members back, removing node 9 is confirmed');
all_agree([0, 1, 2, 3], 'final', 1, 3, 4);

# ---------------------------------------------------------------------------
# 7. A new leader builds on the newest list, not the one it happens to hold
# ---------------------------------------------------------------------------
# Node 3 is down while node 1 is removed, then comes back to lead once node
# 4 stops.  Pushes to node 3 stay blocked, so only its own catch-up before
# the change can tell it node 1 is gone.
my $apply_sig = 'pgbully.rpc_membership_apply(bigint, bigint, bigint, integer[], text[], integer)';
$n3->safe_psql('postgres', "ALTER FUNCTION $apply_sig RENAME TO rpc_membership_apply_off");
$n3->stop;
$n4->psql('postgres', 'SELECT pgbully.remove_node(1)');
$n4->stop;
$n3->start;
ok(wait_for($n3, 'SELECT pgbully.is_leader()', 't', 'node 3 leads'),
    'node 3 leads once node 4 is gone');
is($n3->safe_psql('postgres', $nodes_sql), expected_nodes(1, 3, 4),
    'node 3 missed the removal of node 1');
my $spare = PostgreSQL::Test::Cluster::get_free_port();
$n3->psql('postgres', "SELECT pgbully.add_node(8, '127.0.0.1', $spare)");
is($n3->safe_psql('postgres', $nodes_sql),
    expected_nodes(3, 4) . ",8\@127.0.0.1:$spare",
    'its change keeps the removal it missed');
$n3->safe_psql('postgres',
    'ALTER FUNCTION pgbully.rpc_membership_apply_off(bigint, bigint, bigint, integer[], text[], integer)'
  . ' RENAME TO rpc_membership_apply');

$_->stop for @nodes;

done_testing();
