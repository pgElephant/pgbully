# 007_api.pl - pin the SQL surface of the extension.
#
# Lists every function, view and table in the pgbully schema (see
# t/PgbullyApi.pm) and compares the listing against t/expected/api.out.  Any
# change to a signature, result type, volatility, strictness, privilege or
# view column shows up as a diff, so changes to the API are always deliberate.
#
# After an intended change, regenerate the expected file with
#     PGBULLY_API_REGEN=1 make installcheck PROVE_TESTS=t/007_api.pl
# and review the diff before committing it.  t/013_upgrade.pl then checks
# that sql/pgbully--1.0--2.0.sql makes the same change.

use strict;
use warnings;

use File::Basename qw(dirname);
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use PgbullyApi;

my $expected_file = dirname(__FILE__) . '/expected/api.out';

my $node = PostgreSQL::Test::Cluster->new('pgbapi');
$node->init;
$node->append_conf('postgresql.conf', qq{
shared_preload_libraries = 'pgbully'
pgbully.enabled = off
});
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION pgbully');

my $listing = api_listing($node, 'postgres');

if ($ENV{PGBULLY_API_REGEN})
{
    open(my $fh, '>', $expected_file) or die "cannot write $expected_file: $!";
    print $fh $listing;
    close($fh);
    pass("regenerated $expected_file");
}
else
{
    compare_listings($listing, slurp_file($expected_file),
        'SQL API matches t/expected/api.out',
        'regenerate with PGBULLY_API_REGEN=1 after an intended change');
}

$node->stop;
done_testing();
