#!/bin/bash
# build-deb.sh - the Debian source package of udf2.6-tools, and its one
# binary package, udf26 (architecture all): it holds the source, and its
# installation builds the programs (postinst) and the kernel module (DKMS)
# on the machine, so the same .deb serves Debian 12 and 13.
#
#   scripts/build-deb.sh            source package: build-pkg/udf26_VERSION.orig.tar.xz,
#                                   udf26_VERSION-REV.debian.tar.xz, udf26_VERSION-REV.dsc
#   scripts/build-deb.sh --binary   also build-pkg/udf26_VERSION-REV_all.deb (needs
#                                   debhelper and dh-dkms)
#
# The source is what git has committed (git archive HEAD): nothing else in the
# working tree goes into it. The binaries are built from that source package.
# Install: apt install ./udf26_VERSION-REV_all.deb (pulls the compiler,
# libfuse3-dev, dkms and the kernel headers). scripts/build-deb-vm.sh builds
# and installs it in the test VM (Debian 13) and in a Debian 12 chroot.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
DEBVER=$(dpkg-parsechangelog -S Version)
UPVER=${DEBVER%-*}
OUT=build-pkg
[ "$(sed -n 's/^VERSION := //p' Makefile)" = "$UPVER" ] || { echo "Makefile VERSION and debian/changelog ($UPVER) differ"; exit 1; }
git diff --quiet HEAD -- . ':!build-pkg' || echo "note: uncommitted changes are not in the package (git archive HEAD)"

rm -rf "$OUT"; mkdir -p "$OUT"
git archive --format=tar --prefix="udf26-$UPVER/" HEAD -- . ':!debian' | xz -9 > "$OUT/udf26_$UPVER.orig.tar.xz"
git archive --format=tar --prefix="udf26-$UPVER/" HEAD | tar -x -C "$OUT"
(cd "$OUT" && dpkg-source -b "udf26-$UPVER")
if [ "${1:-}" = --binary ]; then
    (cd "$OUT/udf26-$UPVER" && dpkg-buildpackage -b -us -uc)
    command -v lintian >/dev/null && (cd "$OUT" && lintian --info --profile debian *.changes || true)
fi
ls -la "$OUT" | grep -E "\.(dsc|xz|deb|changes|buildinfo)$"
