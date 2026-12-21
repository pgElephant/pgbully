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
use Time::HiRes qw(usleep time);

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

# Make every call of one RPC on $node fail until rpc_resume(), by renaming
# the function the caller asks for.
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

# Make every push to $node fail until push_resume().
sub push_block  { rpc_block($_[0], 'rpc_kv_apply', $row_args); }
sub push_resume { rpc_resume($_[0], 'rpc_kv_apply', $row_args); }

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

# ---------------------------------------------------------------------------
# 9. kv_put() and kv_delete() report whether a majority holds the write
# ---------------------------------------------------------------------------

# The outcome recorded for the latest command on $key, on the leader.
sub outcome_of
{
    my ($key) = @_;
    return $n2->safe_psql('postgres', qq{
        SELECT status || '|' || coalesce(acked::text, '') || '|'
               || coalesce(needed::text, '') || '|' || coalesce(error_message, '')
        FROM pgbully.get_command_status()
        WHERE key = '$key' ORDER BY command_id DESC LIMIT 1});
}

sub held
{
    my ($key) = @_;
    return $n1->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv_pending WHERE key = '$key'");
}

is($n2->safe_psql('postgres', "SELECT pgbully.kv_put('maj', '1')"),
    't', 'kv_put() returns true once a majority holds the write');
is(outcome_of('maj'), 'applied|2|2|',
    'and command_status shows it applied on both nodes');
is(pushed('maj'), '1', 'the follower has it');
is(held('maj'), '0', 'and holds nothing pending for it');
is($n2->safe_psql('postgres', "SELECT pgbully.kv_delete('maj')"),
    't', 'kv_delete() returns true the same way');
is($n2->safe_psql('postgres',
        "SELECT coalesce(pgbully.kv_delete('maj')::text, 'null')"),
    'false', 'and false for a key that is not there');

# A held row is invisible until the leader commits.
$bg = $n2->background_psql('postgres');
$bg->query_safe("BEGIN");
is($bg->query_safe("SELECT pgbully.kv_put('held', 'x')"), 't',
    'a write in an open transaction is confirmed');
is(held('held'), '1', 'the follower holds it pending');
is($n1->safe_psql('postgres', "SELECT coalesce(pgbully.kv_get('held'), 'absent')"),
    'absent', 'but kv_get() does not see it');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_exists('held')"),
    'f', 'nor kv_exists()');
unlike($n1->safe_psql('postgres', 'SELECT pgbully.kv_list_keys()'),
    qr/"held"/, 'nor kv_list_keys()');
is($n1->safe_psql('postgres', $hash_sql), $n2->safe_psql('postgres', $hash_sql),
    'nor endpoint_hashkv');
like(outcome_of('held'), qr/^proposed\|2\|2\|$/,
    'command_status shows it proposed until the commit');
$bg->query_safe("COMMIT");
is(pushed('held'), '1', 'the commit makes it visible on the follower');
is(held('held'), '0', 'and settles the pending row');
is(outcome_of('held'), 'applied|2|2|', 'command_status shows it applied');

# A rolled-back write is discarded and never becomes visible.
$bg->query_safe("BEGIN");
$bg->query_safe("SELECT pgbully.kv_put('rolled', 'x')");
is(held('rolled'), '1', 'a write that will be rolled back is held');
$bg->query_safe("ROLLBACK");
is(held('rolled'), '0', 'the rollback discards it on the follower');
is(pushed('rolled'), '0', 'and it never became visible there');
like(outcome_of('rolled'), qr/^failed\|.*rolled back$/,
    'command_status shows it failed');

$bg->query_safe("BEGIN");
$bg->query_safe("SAVEPOINT a");
$bg->query_safe("SELECT pgbully.kv_put('rolled2', 'x')");
$bg->query_safe("ROLLBACK TO a");
$bg->query_safe("COMMIT");
is(held('rolled2'), '0', 'a write rolled back to a savepoint is discarded');
is(pushed('rolled2'), '0', 'and never becomes visible either');
like(outcome_of('rolled2'), qr/^failed\|.*savepoint$/,
    'command_status shows it failed');

# With the follower unable to hold the row, two nodes have no majority.
rpc_block($n1, 'rpc_kv_stage', $row_args);
my $t0 = time();
is($n2->safe_psql('postgres', q{
        SET pgbully.kv_write_timeout = '1s';
        SELECT coalesce(pgbully.kv_put('nomaj', 'x')::text, 'null')}),
    'null', 'kv_put() returns NULL when no majority confirms in time');
my $took = time() - $t0;
cmp_ok($took, '>=', 0.9, 'after waiting for the timeout');
cmp_ok($took, '<', 4, 'and not much longer');
is(pushed('nomaj'), '1', 'the write still commits and is pushed');
like(outcome_of('nomaj'), qr/^applied\|2\|2\|$/,
    'command_status shows the commit applied it on both nodes');

$bg->query_safe("BEGIN");
$bg->query_safe("SET LOCAL pgbully.kv_write_timeout = '300ms'");
is($bg->query_safe("SELECT coalesce(pgbully.kv_delete('nomaj')::text, 'null')"),
    'null', 'kv_delete() returns NULL the same way');
like(outcome_of('nomaj'), qr/^proposed\|1\|2\|not confirmed by a majority/,
    'command_status shows it proposed and unconfirmed, held on one node');
$bg->query_safe("ROLLBACK");
like(outcome_of('nomaj'), qr/^failed\|/, 'and failed once rolled back');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('nomaj')"),
    'x', 'the follower never saw the rolled-back delete');
rpc_resume($n1, 'rpc_kv_stage', $row_args);

# A peer at a newer term rejects the write: kv_put() returns false and
# nothing is written.  A stand-in for rpc_kv_stage() plays that peer.  It
# has no sender_id argument, as in an older catalog, so the leader also has
# to fall back to calling it without one.
my $old_row_args = 'text, text, boolean, bigint, bigint';
rpc_block($n1, 'rpc_kv_stage', $row_args);
$n1->safe_psql('postgres', qq{
    CREATE FUNCTION pgbully.rpc_kv_stage($old_row_args) RETURNS bigint
        LANGUAGE sql AS 'SELECT 999999::bigint'});
is($n2->safe_psql('postgres',
        "SELECT coalesce(pgbully.kv_put('rejected', 'x')::text, 'null')"),
    'false', 'kv_put() returns false when a peer is at a newer term');
is($n2->safe_psql('postgres',
        "SELECT count(*) FROM pgbully.kv WHERE key = 'rejected'"),
    '0', 'and the leader keeps nothing of the write');
like(outcome_of('rejected'), qr/^failed\|.*\|rejected: a peer is at term 999999/,
    'command_status shows it rejected');
$n1->safe_psql('postgres',
    "DROP FUNCTION pgbully.rpc_kv_stage($old_row_args)");
rpc_resume($n1, 'rpc_kv_stage', $row_args);

# The commit's push is lost: the follower keeps the row pending, invisible,
# and makes it visible from the leader's table when it catches up.
push_block($n1);
$n2->safe_psql('postgres', "SELECT pgbully.kv_put('lostc', 'x')");
like(outcome_of('lostc'), qr/^proposed\|1\|2\|committed on the leader/,
    'command_status shows a commit the follower did not hear of');
is(held('lostc'), '1', 'the follower still holds the row pending');
is(pushed('lostc'), '0', 'and does not show it');
push_resume($n1);
$n1->safe_psql('postgres', 'SELECT pgbully.kv_sync()');
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('lostc')"),
    'x', 'catching up makes it visible');
is(held('lostc'), '0', 'and settles the pending row');

# The rollback's discard is lost: catching up drops the row once it can no
# longer belong to a transaction still open on the leader.
rpc_block($n1, 'rpc_kv_discard', 'text, bigint, integer');
$n2->safe_psql('postgres',
    "BEGIN; SELECT pgbully.kv_put('lostd', 'x'); ROLLBACK;");
is(held('lostd'), '1', 'a lost discard leaves the row pending');
rpc_resume($n1, 'rpc_kv_discard', 'text, bigint, integer');
$n1->safe_psql('postgres', 'SELECT pgbully.kv_sync()');
is(held('lostd'), '1', 'catching up keeps it while it may still commit');
$n1->safe_psql('postgres', q{
    SET pgbully.kv_write_timeout = '100ms';
    SELECT pg_sleep(0.3);
    SELECT pgbully.kv_sync()});
is(held('lostd'), '0', 'and drops it once it is older than the timeout');
is(pushed('lostd'), '0', 'without ever making it visible');
is(rows_of($n1), rows_of($n2), 'both nodes hold the same rows');
$bg->quit;

# ---------------------------------------------------------------------------
# 10. A version held by an open transaction is not advertised
# ---------------------------------------------------------------------------
# The follower catches up while the leader's transaction is open, then the
# commit push is lost.  If the leader had advertised the open version, the
# follower would have marked itself complete past it and never fetch it.
# Staging is blocked too, so no pending row on the follower can hide that.
rpc_block($n1, 'rpc_kv_stage', $row_args);
my $open = $n2->background_psql('postgres');
$open->query_safe("SET pgbully.kv_write_timeout = '100ms'");
$open->query_safe('BEGIN');
$open->query_safe("SELECT pgbully.kv_put('open', 'late')");
usleep(600_000);    # heartbeats run while the transaction is open
$n1->safe_psql('postgres', 'SELECT pgbully.kv_sync()');
push_block($n1);
$open->query_safe('COMMIT');
push_resume($n1);
rpc_resume($n1, 'rpc_kv_stage', $row_args);
$open->quit;
is($n1->safe_psql('postgres', "SELECT count(*) FROM pgbully.kv WHERE key = 'open'"),
    '0', 'the commit push for the open write was lost');
usleep(600_000);    # now the leader advertises the committed version
is($n1->safe_psql('postgres', "SELECT pgbully.kv_get('open')"),
    'late', 'the follower still pulls it once the transaction has committed');

# ---------------------------------------------------------------------------
# 11. A heartbeat does not wait for the rows offered to a lagging leader
# ---------------------------------------------------------------------------
# A heartbeat advertising version 0 makes node 2 look behind node 1, which
# offers it every row it holds.  A slow stand-in for rpc_kv_apply() on node 2
# records each row offered.  The heartbeat must return at once and leave the
# offer to run on its own.
rpc_block($n2, 'rpc_kv_apply', $row_args);
$n2->safe_psql('postgres', q{
    CREATE TABLE offered (key text);
    CREATE FUNCTION pgbully.rpc_kv_apply(key text, value text, deleted boolean,
                                         version bigint, term bigint,
                                         sender_id integer DEFAULT 0)
        RETURNS bigint LANGUAGE sql
        AS 'INSERT INTO offered VALUES ($1); SELECT pg_sleep(0.3); SELECT 0::bigint'});
my $rows = $n1->safe_psql('postgres', 'SELECT count(*) FROM pgbully.kv');
cmp_ok($rows, '>=', 5, 'node 1 has rows to offer');
my $hb_term = $n1->safe_psql('postgres', 'SELECT pgbully.term()');
my $started = time();
$n1->safe_psql('postgres', "SELECT pgbully.rpc_heartbeat(2, $hb_term, 0)");
my $took = time() - $started;
cmp_ok($took, '<', 1, 'the heartbeat returns without waiting for the offer');
ok(wait_for($n2, 'SELECT count(*) > 1 FROM offered', 't', 'offer'),
    'the rows are offered to the leader afterwards');
$n2->safe_psql('postgres', "DROP FUNCTION pgbully.rpc_kv_apply($row_args)");
rpc_resume($n2, 'rpc_kv_apply', $row_args);

$_->stop('immediate') for @nodes;

done_testing();
