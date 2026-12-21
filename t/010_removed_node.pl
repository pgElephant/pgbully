# 010_removed_node.pl - a node removed while it was down stays out.
#
# Node 3 leads a three-node cluster and is stopped.  Node 2 takes over and
# removes it.  When node 3 starts again it still holds the old membership,
# which names it, and it outranks every member, so it elects itself.  The
# members must not let it lead: they refuse its heartbeats and coordinator
# announcements with an answer that makes it step down, they refuse its
# key/value and log writes, and once it has learned the newer membership it
# stops taking part.
#
# Run with:  make installcheck   (requires the IPC::Run perl module)

use strict;
use warnings;

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

my (@nodes, @ports);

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

for my $i (0 .. 2)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbr$i");
    $node->init;
    push @nodes, $node;
    push @ports, $node->port;
}

my $membership = join(', ',
    map { ($_ + 1) . ": host=127.0.0.1 port=$ports[$_] dbname=postgres user=$ENV{USER}" }
      (0 .. 2));

for my $i (0 .. 2)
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
pgbully.kv_write_timeout = '1s'
EOC
}

$_->start for @nodes;
$_->safe_psql('postgres', 'CREATE EXTENSION pgbully') for @nodes;

my ($n1, $n2, $n3) = @nodes;

ok(wait_for($n3, 'SELECT pgbully.is_leader()', 't', 'initial'), 'node 3 leads');
ok(wait_for($n1, 'SELECT pgbully.leader()', '3', 'initial'), 'node 1 follows node 3');

# ---------------------------------------------------------------------------
# Node 3 goes down and is removed by the new leader.
# ---------------------------------------------------------------------------
$n3->stop('fast');
ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'node 2 takes over'),
    'node 2 leads once node 3 is down');
is($n2->safe_psql('postgres', 'SELECT pgbully.remove_node(3)'), 't',
    'node 3 is removed while it is down');

# ---------------------------------------------------------------------------
# Node 3 comes back with the old membership.
# ---------------------------------------------------------------------------
$n3->start;

ok(wait_for($n3, 'SELECT pgbully.test()', 'f', 'node 3 learns'),
    'node 3 learns that it is no longer a member');

# Watch for a few election timeouts: node 3 must never lead again, and the
# members must stay with node 2.
my $n3_led = 0;
my $n2_lost = 0;
foreach (1 .. 20)
{
    $n3_led++ if $n3->safe_psql('postgres', 'SELECT pgbully.is_leader()') eq 't';
    $n2_lost++ if $n2->safe_psql('postgres', 'SELECT pgbully.is_leader()') ne 't';
    usleep(250_000);
}
is($n3_led, 0, 'the removed node does not lead');
is($n2_lost, 0, 'node 2 keeps the leadership');
is($n1->safe_psql('postgres', 'SELECT pgbully.leader()'), '2',
    'node 1 still follows node 2');

# ---------------------------------------------------------------------------
# Writes from the removed node are refused.
# ---------------------------------------------------------------------------
my ($rc, $out, $err) = $n3->psql('postgres', "SELECT pgbully.kv_put('rogue', 'x')");
isnt($out, 't', 'kv_put() on the removed node is not confirmed');
sleep(1);
is($n1->safe_psql('postgres', "SELECT count(*) FROM pgbully.kv WHERE key = 'rogue'"),
    '0', 'a member does not apply the removed node\'s write');
is($n2->safe_psql('postgres', "SELECT count(*) FROM pgbully.kv WHERE key = 'rogue'"),
    '0', 'the leader does not apply the removed node\'s write');

# The data and membership handlers refuse a sender that is not a member,
# whatever term it claims.
my $term = $n1->safe_psql('postgres', 'SELECT pgbully.term()') + 100;
$n1->safe_psql('postgres', <<"SQL");
SELECT pgbully.rpc_kv_apply('direct', 'x', false, 1000000, $term, sender_id => 3);
SELECT pgbully.rpc_kv_stage('staged', 'x', false, 1000001, $term, sender_id => 3);
SQL
is($n1->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv WHERE key IN ('direct', 'staged')"),
    '0', 'rpc_kv_apply() refuses a non-member');
is($n1->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv_pending WHERE key = 'staged'"),
    '0', 'rpc_kv_stage() refuses a non-member');
is($n1->safe_psql('postgres',
        "SELECT pgbully.rpc_kv_stage('staged', 'x', false, 1000001, $term,"
      . " sender_id => 3) IS NULL"),
    't', 'rpc_kv_stage() answers a non-member with NULL');
is($n1->safe_psql('postgres',
        "SELECT pgbully.rpc_log_apply(1000000, $term, 'x', 0, $term,"
      . " sender_id => 3) IS NULL"),
    't', 'rpc_log_apply() refuses a non-member');
is($n1->safe_psql('postgres', <<"SQL"),
SELECT pgbully.rpc_membership_apply($term, $term, 1, '{1,2}',
                                    '{"host=127.0.0.1","host=127.0.0.1"}',
                                    sender_id => 3)
SQL
    'f', 'rpc_membership_apply() refuses a non-member');
is($n1->safe_psql('postgres',
        "SELECT pgbully.rpc_heartbeat(3, $term) > $term"),
    't', 'a heartbeat from a non-member is answered with a higher term');
is($n1->safe_psql('postgres',
        "SELECT pgbully.rpc_coordinator(3, $term) > $term"),
    't', 'a coordinator from a non-member is answered with a higher term');
is($n1->safe_psql('postgres', 'SELECT pgbully.leader()'), '2',
    'node 1 still follows node 2 after all that');

$_->stop for @nodes;
done_testing();
