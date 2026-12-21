# 005_log.pl - the replicated log.
#
# Three nodes; node 3 leads.  Checks that appends are leader-only, that
# entries reach the followers in order and are committed once a majority
# holds them, that a follower which lost a push or was down catches up, that
# a new leader first takes the entries it lacks from its peers, and that the
# applied index survives a restart.
#
# A push is made to fail by renaming pgbully.rpc_log_apply() on the follower
# for a moment, as t/003_kv_replication.pl does for the key/value store.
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

my $apply_sig = 'pgbully.rpc_log_apply(bigint, bigint, text, bigint, bigint, integer, bigint)';

sub push_block
{
    my ($node) = @_;
    $node->safe_psql('postgres',
        "ALTER FUNCTION $apply_sig RENAME TO rpc_log_apply_off");
}

sub push_resume
{
    my ($node) = @_;
    $node->safe_psql('postgres',
        'ALTER FUNCTION pgbully.rpc_log_apply_off(bigint, bigint, text, bigint, bigint, integer, bigint)'
      . ' RENAME TO rpc_log_apply');
}

# Entries held on $node, as index:data pairs, in index order.
sub entries_of
{
    my ($node) = @_;
    return $node->safe_psql('postgres',
        "SELECT coalesce(string_agg(log_index || ':' || data, ',' ORDER BY log_index), '')"
      . ' FROM pgbully.log');
}

sub stat_of
{
    my ($node, $col) = @_;
    return $node->safe_psql('postgres',
        "SELECT $col FROM pgbully.log_get_stats()");
}

for my $i (0 .. 2)
{
    my $node = PostgreSQL::Test::Cluster->new("pgblog$i");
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
$_->safe_psql('postgres', 'CREATE EXTENSION pgbully') for @nodes;

my ($n1, $n2, $n3) = @nodes;

ok(wait_for($n3, 'SELECT pgbully.is_leader()', 't', 'initial'),
    'node 3 leads');
ok(wait_for($_, 'SELECT pgbully.get_leader()', '3', 'initial'),
    'node ' . $_->name . ' follows it') for ($n1, $n2);

# ---------------------------------------------------------------------------
# 1. Appends are leader-only and reach every follower, committed
# ---------------------------------------------------------------------------
is($n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('e1')"),
    't', 'replicate_entry() on the leader reports a majority');
is($n1->safe_psql('postgres', 'SELECT pgbully.log_get_entry(1)'),
    'e1', 'the entry reaches node 1');
is($n2->safe_psql('postgres', 'SELECT pgbully.log_get_entry(1)'),
    'e1', 'and node 2');
is(stat_of($n3, 'commit_index'), '1', 'the leader has it committed');
is($n1->safe_psql('postgres', 'SELECT committed FROM pgbully.log WHERE log_index = 1'),
    't', 'and so does a follower once it catches up');

my ($rc, $out, $err) = $n1->psql('postgres',
    "SELECT pgbully.replicate_entry('nope')");
like($err, qr/not the leader/, 'replicate_entry() raises on a follower');
($rc, $out, $err) = $n1->psql('postgres', "SELECT pgbully.log_append(1, 'nope')");
like($err, qr/not the leader/, 'and so does log_append()');

my $term = $n3->safe_psql('postgres', 'SELECT pgbully.term()');
is($n3->safe_psql('postgres', "SELECT pgbully.log_append($term, 'e2')"),
    't', 'log_append() takes the current term');
my $errors = stat_of($n3, 'errors');
is($n3->safe_psql('postgres', "SELECT pgbully.log_append($term + 1, 'bad')"),
    'f', 'but refuses a term from the future');
is(stat_of($n3, 'errors'), $errors + 1, 'and counts the refusal as an error');
is($n3->safe_psql('postgres', 'SELECT pgbully.log_get_entry(3)'),
    '', 'nothing was stored for the refused append');

# ---------------------------------------------------------------------------
# 2. An append takes effect even if the caller rolls back, like nextval()
# ---------------------------------------------------------------------------
$n3->safe_psql('postgres',
    "BEGIN; SELECT pgbully.replicate_entry('e3'); ROLLBACK;");
is($n3->safe_psql('postgres', 'SELECT pgbully.log_get_entry(3)'),
    'e3', 'the leader keeps an entry whose caller rolled back');
is($n1->safe_psql('postgres', 'SELECT pgbully.log_get_entry(3)'),
    'e3', 'and so does the follower: the copies never disagree');

# ---------------------------------------------------------------------------
# 3. A lost push is pulled by the next read, or sent with the next entry
# ---------------------------------------------------------------------------
push_block($n1);
$n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('e4')");
push_resume($n1);
is($n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.log WHERE log_index = 4'),
    '0', 'node 1 missed entry 4');
usleep(600_000);    # a heartbeat advertises the leader's index
is($n1->safe_psql('postgres', 'SELECT pgbully.log_get_entry(4)'),
    'e4', 'its next read pulls the entry it missed');
is(entries_of($n1), entries_of($n3), 'node 1 now holds what the leader holds');

# A follower takes an entry only if it holds the one before it, so the
# leader sends a follower that missed one what it lacks along with the next.
push_block($n1);
$n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('e5')");
push_resume($n1);
is($n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.log WHERE log_index = 5'),
    '0', 'node 1 missed entry 5');

push_block($n2);
$n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('e6')");
push_resume($n2);
is($n1->safe_psql('postgres',
        'SELECT string_agg(data, \',\' ORDER BY log_index) FROM pgbully.log'
      . ' WHERE log_index IN (5, 6) AND committed'),
    'e5,e6', 'the next entry brought node 1 entry 5 too, and both committed');
is($n2->safe_psql('postgres', 'SELECT pgbully.log_sync_with_leader()'),
    't', 'log_sync_with_leader() reports the follower caught up');
is(entries_of($n2), entries_of($n3), 'and it holds what the leader holds');

# ---------------------------------------------------------------------------
# 4. A follower that was down catches up after a restart
# ---------------------------------------------------------------------------
$n1->stop;
$n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('e7')");
$n1->start;
ok(wait_for($n1, 'SELECT pgbully.get_leader()', '3', 'node 1 back'),
    'node 1 is back and follows node 3');
is($n1->safe_psql('postgres', 'SELECT pgbully.log_sync_with_leader()'),
    't', 'and catches up');
is(entries_of($n1), entries_of($n3), 'with every entry');

# ---------------------------------------------------------------------------
# 5. The applied index survives a restart
# ---------------------------------------------------------------------------
is($n1->safe_psql('postgres', 'SELECT pgbully.log_apply(5)'),
    't', 'log_apply() records a committed entry');
is($n1->safe_psql('postgres', 'SELECT pgbully.get_applied_index()'),
    '5', 'get_applied_index() reports it');
is($n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.log WHERE applied'),
    '5', 'the entries up to it are marked applied');
is($n1->safe_psql('postgres', 'SELECT pgbully.log_apply(99)'),
    'f', 'log_apply() refuses an entry it does not hold');
$n1->restart;
is($n1->safe_psql('postgres', 'SELECT pgbully.get_applied_index()'),
    '5', 'the applied index survives a restart');
$n1->safe_psql('postgres', 'SELECT pgbully.record_applied_index(2)');
is($n1->safe_psql('postgres', 'SELECT pgbully.get_applied_index()'),
    '2', 'record_applied_index() sets it outright');
is($n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.log WHERE applied'),
    '2', 'and the applied flags follow');
ok(wait_for($n1, 'SELECT pgbully.get_leader()', '3', 'node 1 back again'),
    'node 1 follows node 3 again');

# ---------------------------------------------------------------------------
# 6. Without a majority an entry is stored but not committed
# ---------------------------------------------------------------------------
$n1->stop;
$n2->stop;
is($n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('lonely')"),
    '', 'replicate_entry() returns NULL without a majority');
my $lonely = stat_of($n3, 'last_index');
is($n3->safe_psql('postgres',
        "SELECT committed FROM pgbully.log WHERE log_index = $lonely"),
    'f', 'and the entry is held uncommitted');
$n1->start;
$n2->start;
ok(wait_for($_, 'SELECT pgbully.get_leader()', '3', 'back'),
    'node ' . $_->name . ' rejoins') for ($n1, $n2);
$_->safe_psql('postgres', 'SELECT pgbully.log_sync_with_leader()') for ($n1, $n2);

# ---------------------------------------------------------------------------
# 7. A new leader first takes the entries it lacks from its peers
# ---------------------------------------------------------------------------
push_block($n2);
$n3->safe_psql('postgres', "SELECT pgbully.replicate_entry('only13')");
push_resume($n2);
my $only = stat_of($n3, 'last_index');
is($n2->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.log WHERE log_index = $only"),
    '0', 'node 2 missed the last entry');
$n3->stop;
ok(wait_for($n2, 'SELECT pgbully.is_leader()', 't', 'failover'),
    'node 2 leads once node 3 is gone');
is($n2->safe_psql('postgres', "SELECT pgbully.replicate_entry('after')"),
    't', 'the new leader appends with node 1 as its majority');
is($n2->safe_psql('postgres', "SELECT pgbully.log_get_entry($only)"),
    'only13', 'having first taken the entry it missed from node 1');
is($n2->safe_psql('postgres', 'SELECT pgbully.log_get_entry(' . ($only + 1) . ')'),
    'after', 'so its own entry goes after it rather than over it');
is(entries_of($n1), entries_of($n2), 'and both survivors agree');

$_->stop('immediate') for ($n1, $n2);

done_testing();
