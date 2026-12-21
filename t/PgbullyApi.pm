# PgbullyApi.pm - list the SQL surface of the extension, for the tests that
# pin it (t/007_api.pl) and that check an upgraded install against a fresh one
# (t/013_upgrade.pl).
#
# The listing names every function, view and table in the pgbully schema, as
# the catalogs describe them: signatures, results, volatility, strictness,
# privileges and columns.  Internal objects (rpc_*) are listed in a section of
# their own.
#
# Privileges are listed per grantee, with the public pseudo-role written as
# PUBLIC.  The owner is left out: it holds every privilege, and the set of
# table privileges grew in PostgreSQL 17, so listing it would differ between
# versions.

package PgbullyApi;

use strict;
use warnings;

use Exporter 'import';
use PostgreSQL::Test::Utils;
use Test::More;

our @EXPORT = qw(api_listing compare_listings);

# Privileges as "grantee=privileges" items, the owner left out.
sub acl_expr
{
    my ($acl, $owner, $kind) = @_;
    return qq{coalesce((
        SELECT string_agg(g || '=' || p, ' ' ORDER BY g COLLATE "C")
        FROM (SELECT CASE WHEN a.grantee = 0 THEN 'PUBLIC'
                          ELSE a.grantee::regrole::text END AS g,
                     string_agg(a.privilege_type, ',' ORDER BY a.privilege_type) AS p
              FROM aclexplode(coalesce($acl, acldefault('$kind', $owner))) a
              WHERE a.grantee <> $owner
              GROUP BY 1) s), '-')};
}

# The listing of the pgbully schema in database $db on $node.
sub api_listing
{
    my ($node, $db) = @_;
    my $func_acl = acl_expr('p.proacl', 'p.proowner', 'f');
    my $rel_acl = acl_expr('c.relacl', 'c.relowner', 'r');

    my $functions = sub {
        my ($internal) = @_;
        my $cond = $internal
          ? "p.proname LIKE 'rpc\\_%'"
          : "p.proname NOT LIKE 'rpc\\_%'";
        return $node->safe_psql($db, qq{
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
        return $node->safe_psql($db, qq{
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

    return join("\n",
        '== functions', $functions->(0),
        '', '== internal functions (rpc_*)', $functions->(1),
        '', '== views', $relations->('v'),
        '', '== tables', $relations->('r')) . "\n";
}

# Pass if $got equals $want; otherwise fail and show the lines that differ.
sub compare_listings
{
    my ($got, $want, $label, $hint) = @_;
    my %w = map { $_ => 1 } split /\n/, $want;
    my %g = map { $_ => 1 } split /\n/, $got;
    return ok($got eq $want, $label) || diag(join("\n",
            (map { "- $_" } grep { !$g{$_} } split /\n/, $want),
            (map { "+ $_" } grep { !$w{$_} } split /\n/, $got),
            ($hint // ())));
}

1;
