# 007_api.pl - pin the SQL surface of the extension.
#
# Lists every function, view and table in the pgbully schema, as the catalogs
# describe them, and compares the listing against t/expected/api.out.  Any
# change to a signature, result type, volatility, strictness, privilege or
# view column shows up as a diff, so changes to the API are always deliberate.
# Internal objects (rpc_*) are listed in a section of their own.
#
# Privileges are listed per grantee, with the public pseudo-role written as
# PUBLIC.  The owner is left out: it holds every privilege, and the set of
# table privileges grew in PostgreSQL 17, so listing it would differ between
# versions.
#
# After an intended change, regenerate the expected file with
#     PGBULLY_API_REGEN=1 make installcheck PROVE_TESTS=t/007_api.pl
# and review the diff before committing it.

use strict;
use warnings;

use File::Basename qw(dirname);
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $expected_file = dirname(__FILE__) . '/expected/api.out';

my $node = PostgreSQL::Test::Cluster->new('pgbapi');
$node->init;
$node->append_conf('postgresql.conf', qq{
shared_preload_libraries = 'pgbully'
pgbully.enabled = off
});
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION pgbully');

# Privileges as "grantee=privileges" items, the owner left out.
my $acl_expr = sub {
    my ($acl, $owner, $kind) = @_;
    return qq{coalesce((
        SELECT string_agg(g || '=' || p, ' ' ORDER BY g COLLATE "C")
        FROM (SELECT CASE WHEN a.grantee = 0 THEN 'PUBLIC'
                          ELSE a.grantee::regrole::text END AS g,
                     string_agg(a.privilege_type, ',' ORDER BY a.privilege_type) AS p
              FROM aclexplode(coalesce($acl, acldefault('$kind', $owner))) a
              WHERE a.grantee <> $owner
              GROUP BY 1) s), '-')};
};

my $func_acl = $acl_expr->('p.proacl', 'p.proowner', 'f');
my $rel_acl  = $acl_expr->('c.relacl', 'c.relowner', 'r');

my $functions = sub {
    my ($internal) = @_;
    my $cond = $internal ? "p.proname LIKE 'rpc\\_%'" : "p.proname NOT LIKE 'rpc\\_%'";
    return $node->safe_psql('postgres', qq{
        SELECT p.proname || '(' || pg_get_function_identity_arguments(p.oid) || ')'
               || ' returns ' || pg_get_function_result(p.oid)
               || ' | ' || CASE p.provolatile WHEN 'i' THEN 'immutable'
                                              WHEN 's' THEN 'stable'
                                              ELSE 'volatile' END
               || CASE WHEN p.proisstrict THEN ' strict' ELSE '' END
               || ' | ' || $func_acl
        FROM pg_proc p
        WHERE p.pronamespace = 'pgbully'::regnamespace AND $cond
        ORDER BY p.proname COLLATE "C",
                 pg_get_function_identity_arguments(p.oid) COLLATE "C"});
};

my $relations = sub {
    my ($relkind) = @_;
    return $node->safe_psql('postgres', qq{
        SELECT c.relname || ' | ' || $rel_acl || E'\\n' || (
                   SELECT string_agg('    ' || a.attname || ' '
                                     || format_type(a.atttypid, a.atttypmod),
                                     E'\\n' ORDER BY a.attnum)
                   FROM pg_attribute a
                   WHERE a.attrelid = c.oid AND a.attnum > 0
                     AND NOT a.attisdropped)
        FROM pg_class c
        WHERE c.relnamespace = 'pgbully'::regnamespace AND c.relkind = '$relkind'
        ORDER BY c.relname COLLATE "C"});
};

my $listing = join("\n",
    '== functions', $functions->(0),
    '', '== internal functions (rpc_*)', $functions->(1),
    '', '== views', $relations->('v'),
    '', '== tables', $relations->('r')) . "\n";

if ($ENV{PGBULLY_API_REGEN})
{
    open(my $fh, '>', $expected_file) or die "cannot write $expected_file: $!";
    print $fh $listing;
    close($fh);
    pass("regenerated $expected_file");
}
else
{
    my $expected = slurp_file($expected_file);
    my %want = map { $_ => 1 } split /\n/, $expected;
    my %have = map { $_ => 1 } split /\n/, $listing;
    ok($listing eq $expected, 'SQL API matches t/expected/api.out')
      or diag(join("\n",
            (map { "- $_" } grep { !$have{$_} } split /\n/, $expected),
            (map { "+ $_" } grep { !$want{$_} } split /\n/, $listing),
            'regenerate with PGBULLY_API_REGEN=1 after an intended change'));
}

$node->stop;
done_testing();
