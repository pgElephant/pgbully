# 013_upgrade.pl - upgrading from 1.0 to 2.0.
#
# Part 1 installs 1.0, upgrades it with ALTER EXTENSION, and checks that the
# result is exactly a fresh 2.0 install: the same functions, views, tables,
# privileges (t/expected/api.out), extension members and dumped tables.  A
# change made to sql/pgbully--2.0.sql but not to sql/pgbully--1.0--2.0.sql
# fails here.
#
# Part 2 upgrades a running three-node cluster one node at a time, restarting
# each node as a binary upgrade would, while the others stay on 1.0.  Leader
# election, key/value writes and log entries must keep working throughout,
# and nothing written before or during the upgrade may be lost.
#
# Every node runs the same build, so part 2 mixes extension versions, not
# binaries: it checks that the 2.0 library serves a 1.0 catalog and that
# nodes at 1.0 and 2.0 talk to each other.
#
# Run with:  make installcheck   (requires the IPC::Run perl module)

use strict;
use warnings;

use File::Basename qw(dirname);
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);
use PgbullyApi;

my $expected_file = dirname(__FILE__) . '/expected/api.out';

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

# The objects that belong to the extension, and the tables pg_dump keeps.
sub members_of
{
    my ($node, $db) = @_;
    return $node->safe_psql($db, q{
        SELECT string_agg(pg_describe_object(classid, objid, objsubid), E'\n'
                          ORDER BY pg_describe_object(classid, objid, objsubid)
                          COLLATE "C")
        FROM pg_depend
        WHERE refclassid = 'pg_extension'::regclass
          AND refobjid = (SELECT oid FROM pg_extension WHERE extname = 'pgbully')
          AND deptype = 'e'});
}

sub dumped_tables_of
{
    my ($node, $db) = @_;
    return $node->safe_psql($db, q{
        SELECT array_to_string(ARRAY(SELECT c::regclass::text
                                     FROM unnest(extconfig) c ORDER BY 1), ',')
        FROM pg_extension WHERE extname = 'pgbully'});
}

sub extversion
{
    my ($node) = @_;
    return $node->safe_psql('postgres',
        "SELECT extversion FROM pg_extension WHERE extname = 'pgbully'");
}

# ---------------------------------------------------------------------------
# 1. An upgraded 1.0 install is a fresh 2.0 install
# ---------------------------------------------------------------------------
my $single = PostgreSQL::Test::Cluster->new('pgbupg');
$single->init;
$single->append_conf('postgresql.conf', qq{
shared_preload_libraries = 'pgbully'
pgbully.enabled = off
});
$single->start;
$single->safe_psql('postgres', 'CREATE DATABASE fresh');
$single->safe_psql('postgres', 'CREATE DATABASE upgraded');

$single->safe_psql('fresh', 'CREATE EXTENSION pgbully');
$single->safe_psql('upgraded', "CREATE EXTENSION pgbully VERSION '1.0'");
is($single->safe_psql('upgraded',
        "SELECT extversion FROM pg_extension WHERE extname = 'pgbully'"),
    '1.0', '1.0 can still be installed');

$single->safe_psql('upgraded', "ALTER EXTENSION pgbully UPDATE TO '2.0'");
is($single->safe_psql('upgraded',
        "SELECT extversion FROM pg_extension WHERE extname = 'pgbully'"),
    '2.0', 'ALTER EXTENSION brings it to 2.0');
is($single->safe_psql('upgraded',
        "SELECT pgbully.get_version() LIKE '%2.0'"),
    't', 'and get_version() reports 2.0');

my $hint = 'make the change in sql/pgbully--1.0--2.0.sql too';
compare_listings(api_listing($single, 'upgraded'), slurp_file($expected_file),
    'the upgraded API matches t/expected/api.out', $hint);
compare_listings(members_of($single, 'upgraded'), members_of($single, 'fresh'),
    'the upgraded extension owns the same objects as a fresh one', $hint);
is(dumped_tables_of($single, 'upgraded'), dumped_tables_of($single, 'fresh'),
    'and marks the same tables for pg_dump');

$single->stop;

# ---------------------------------------------------------------------------
# 2. A rolling upgrade of a running 1.0 cluster
# ---------------------------------------------------------------------------
my (@nodes, @ports);
for my $i (0 .. 2)
{
    my $node = PostgreSQL::Test::Cluster->new("pgbroll$i");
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
EOC
}

$_->start for @nodes;
$_->safe_psql('postgres', "CREATE EXTENSION pgbully VERSION '1.0'") for @nodes;
my ($n1, $n2, $n3) = @nodes;

ok(wait_for($_, 'SELECT pgbully.get_leader()', '3', 'initial'),
    'a 1.0 cluster elects node 3') for @nodes;

# Write through whichever node leads, and check every node sees it.
my $round = 0;
sub write_and_check
{
    my ($leader, $label) = @_;
    $round++;
    is($leader->safe_psql('postgres', "SELECT pgbully.kv_put('k$round', 'v$round')"),
        't', "$label: a key/value write is held by a majority");
    is($leader->safe_psql('postgres',
            "SELECT pgbully.replicate_entry('entry $round')"),
        't', "$label: a log entry is committed");
    for my $node (@nodes)
    {
        ok(wait_for($node, "SELECT pgbully.kv_get('k$round')", "v$round", $label),
            "$label: node " . $node->safe_psql('postgres', 'SELECT pgbully.node_id()')
              . ' has the write');
    }
}

write_and_check($n3, 'all at 1.0');

# Upgrade a follower: stop, start (the binary upgrade), ALTER EXTENSION.
$n1->restart;
$n1->safe_psql('postgres', "ALTER EXTENSION pgbully UPDATE TO '2.0'");
is(extversion($n1), '2.0', 'node 1 is at 2.0');
ok(wait_for($n1, 'SELECT pgbully.get_leader()', '3', 'node 1 upgraded'),
    'node 1 follows the 1.0 leader again');
write_and_check($n3, 'node 1 at 2.0');

# Upgrade the leader: node 2, still at 1.0, takes over while it is down.
$n3->stop;
ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'leader down'),
    'node 2 (1.0) leads while node 3 is down');
is($n2->safe_psql('postgres', "SELECT pgbully.kv_put('during', 'x')"),
    't', 'a write while the leader is upgraded is held by a majority');
$n3->start;
$n3->safe_psql('postgres', "ALTER EXTENSION pgbully UPDATE TO '2.0'");
is(extversion($n3), '2.0', 'node 3 is at 2.0');
ok(wait_for($_, 'SELECT pgbully.get_leader()', '3', 'node 3 upgraded'),
    'node 3 (2.0) leads again') for @nodes;
ok(wait_for($n3, "SELECT pgbully.kv_get('during')", 'x', 'node 3 upgraded'),
    'and holds the write made while it was down');
write_and_check($n3, 'nodes 1 and 3 at 2.0');

# Upgrade the last node.
$n2->restart;
$n2->safe_psql('postgres', "ALTER EXTENSION pgbully UPDATE TO '2.0'");
is(extversion($_), '2.0', 'every node is at 2.0') for @nodes;
ok(wait_for($n2, 'SELECT pgbully.get_leader()', '3', 'all upgraded'),
    'node 2 follows node 3');
write_and_check($n3, 'all at 2.0');

# Nothing written along the way is missing anywhere.
my $want = $n3->safe_psql('postgres',
    "SELECT string_agg(key || '=' || value, ',' ORDER BY key) FROM pgbully.kv WHERE NOT deleted");
for my $node (@nodes)
{
    ok(wait_for($node,
            "SELECT string_agg(key || '=' || value, ',' ORDER BY key) FROM pgbully.kv WHERE NOT deleted",
            $want, 'final'),
        'node ' . $node->safe_psql('postgres', 'SELECT pgbully.node_id()')
          . ' holds every key written during the upgrade');
}
for my $i (1 .. $round)
{
    is($n3->safe_psql('postgres', "SELECT pgbully.log_get_entry($i)"),
        "entry $i", "log entry $i survives the upgrade");
}

$_->stop for @nodes;
done_testing();
