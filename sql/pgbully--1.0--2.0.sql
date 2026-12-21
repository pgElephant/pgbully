/* pgbully--1.0--2.0.sql */

-- Guard against loading the bare script.
\echo Use "ALTER EXTENSION pgbully UPDATE TO '2.0'" to load this file. \quit

-- ---------------------------------------------------------------------------
-- Upgrade from pgBully 1.0 to 2.0.
--
-- 2.0 is in development.  Every change made to sql/pgbully--2.0.sql must be
-- made here too, so that an upgraded install ends up with exactly the objects,
-- signatures and privileges of a fresh one; t/013_upgrade.pl checks that.
--
-- A new function needs its GRANT or REVOKE here as well: functions are created
-- with EXECUTE granted to PUBLIC, and the install script's blanket
-- REVOKE ALL ON ALL FUNCTIONS does not run again on an upgrade.
--
-- So far 2.0 has made no change to the SQL objects of 1.0.
-- ---------------------------------------------------------------------------
