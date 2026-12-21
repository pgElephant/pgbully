# Build with: rpmbuild --define "pgmajorversion 18" -bb pgbully.spec
# (packaging/rpm/build.sh does this from a source tarball).
%{!?pgmajorversion:%global pgmajorversion 18}
%global pginstdir /usr/pgsql-%{pgmajorversion}
%global sname pgbully

# The module is built with pg_config's CFLAGS, which need not include -g, so
# there may be no debug information to split out.
%global debug_package %{nil}

Name:           %{sname}_%{pgmajorversion}
Version:        2.0
Release:        1%{?dist}
Summary:        Bully-algorithm leader election for PostgreSQL %{pgmajorversion}
License:        PostgreSQL
URL:            https://github.com/pgElephant/pgbully
Source0:        https://github.com/pgElephant/pgbully/releases/download/v%{version}/%{sname}-%{version}.tar.gz

BuildRequires:  postgresql%{pgmajorversion}-devel
BuildRequires:  gcc
BuildRequires:  make

Requires:       postgresql%{pgmajorversion}-server

%description
pgBully turns a set of PostgreSQL servers into a cluster that always agrees
on a single leader.  A background worker on each server exchanges heartbeat
and election messages with its peers over libpq and runs the Bully
algorithm: the reachable server with the highest id leads, and failover to
the next-highest is automatic.  No external coordinator is needed.

This package is built for PostgreSQL %{pgmajorversion}.  pgbully must be
listed in shared_preload_libraries.

%prep
%autosetup -n %{sname}-%{version}

%build
%make_build PG_CONFIG=%{pginstdir}/bin/pg_config with_llvm=no

%install
%make_install PG_CONFIG=%{pginstdir}/bin/pg_config with_llvm=no

%files
%license LICENSE
%doc README.md CHANGELOG.md
%{pginstdir}/lib/pgbully.so
%{pginstdir}/share/extension/pgbully.control
%{pginstdir}/share/extension/pgbully--*.sql

%changelog
* Mon Dec 21 2026 pgEdge, Inc. <support@pgedge.com> - 2.0-1
- Development version 2.0.

* Mon Dec 21 2026 pgEdge, Inc. <support@pgedge.com> - 1.0-1
- pgBully 1.0.
