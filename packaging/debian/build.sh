#!/bin/bash
#
# Build the Debian package of pgBully for one PostgreSQL major version from a
# source tarball made by packaging/source-tarball.sh.
#
#   packaging/debian/build.sh TARBALL PG_MAJOR OUTDIR
#
# The result is postgresql-PG_MAJOR-pgbully_VERSION-1~CODENAME_ARCH.deb in
# OUTDIR.  Build dependencies are checked by dpkg-buildpackage.
#
set -euo pipefail

if [ $# -ne 3 ]; then
    echo "usage: $0 TARBALL PG_MAJOR OUTDIR" >&2
    exit 2
fi
tarball=$(realpath "$1")
pg=$2
mkdir -p "$3"
outdir=$(realpath "$3")
here=$(cd "$(dirname "$0")" && pwd)

name=$(basename "$tarball" .tar.gz)            # pgbully-1.0
version=${name#pgbully-}
codename=$(sed -n 's/^VERSION_CODENAME=//p' /etc/os-release)
debversion="$version-1~$codename"

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
ln -s "$tarball" "$work/pgbully_$version.orig.tar.gz"
tar -C "$work" -xzf "$tarball"
src="$work/$name"

subst() {
    sed -e "s/@PG_MAJOR@/$pg/g" "$1"
}

mkdir -p "$src/debian/source"
subst "$here/control.in" > "$src/debian/control"
subst "$here/rules.in" > "$src/debian/rules"
chmod 755 "$src/debian/rules"
cp "$here/copyright" "$src/debian/copyright"
echo '3.0 (quilt)' > "$src/debian/source/format"
cat > "$src/debian/changelog" <<CHANGELOG
pgbully ($debversion) $codename; urgency=medium

  * pgBully $version for PostgreSQL $pg.  See CHANGELOG.md.

 -- pgEdge, Inc. <support@pgedge.com>  $(date -R)
CHANGELOG

(cd "$src" && dpkg-buildpackage -us -uc -b)

cp "$work"/postgresql-"$pg"-pgbully_"$debversion"_*.deb "$outdir"/
ls -l "$outdir"
