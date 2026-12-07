#!/bin/bash
# build-deb-vm.sh - build the udf26 package in the test VM (Debian 13) from
# the source package (scripts/build-deb.sh), then install it with apt there
# (the programs build, DKMS builds the module for the VM's kernel) and in a
# Debian 12 (bookworm) chroot (the programs build). The .deb lands in
# build-pkg/.
#
#   scripts/build-deb-vm.sh       (UDF_VM from tests/local.env)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
source tests/local.env
DEBVER=$(dpkg-parsechangelog -S Version); UPVER=${DEBVER%-*}
DEB=udf26_${DEBVER}_all.deb
ls build-pkg/udf26_"$DEBVER".dsc >/dev/null || { echo "run scripts/build-deb.sh first"; exit 1; }
R=/opt/udf-test/deb; CH=/opt/udf-test/chroot-bookworm
ssh "$UDF_VM" "rm -rf $R && mkdir -p $R"
scp -q build-pkg/udf26_"$UPVER".orig.tar.xz build-pkg/udf26_"$DEBVER".debian.tar.xz build-pkg/udf26_"$DEBVER".dsc "$UDF_VM:$R/"
ssh "$UDF_VM" "set -e
    export DEBIAN_FRONTEND=noninteractive
    apt-get -qq update
    apt-get -qq install -y build-essential debhelper dh-dkms lintian debootstrap >/dev/null
    cd $R
    (dpkg-source -x udf26_$DEBVER.dsc src >/dev/null && cd src && dpkg-buildpackage -us -uc >../build.log 2>&1) ||
        { tail -30 build.log; exit 1; }
    echo '== built'; ls -la $DEB
    echo '== lintian'; lintian --profile debian udf26_${DEBVER}_*.changes || true
    echo '== install on Debian 13 (this VM)'
    apt-get install -y ./$DEB 2>&1 | grep -E '^udf26|DKMS|dkms|Setting up udf26|error' || true
    dkms status udf26
    for p in udf26fs mkudf26 udf-drive udf-inspect udf26-unlock; do printf '%s: ' \$p; \$p --version 2>&1 | head -1; done
    ls -la /usr/sbin/mount.udf26; modinfo -n udf26
    echo '== install on Debian 12 (chroot)'
    if [ ! -x $CH/usr/bin/apt-get ]; then
        debootstrap --variant=minbase bookworm $CH http://deb.debian.org/debian >/dev/null
    fi
    cp $DEB $CH/tmp/
    chroot $CH sh -c 'apt-get -qq update && DEBIAN_FRONTEND=noninteractive apt-get install -y /tmp/$DEB 2>&1 | grep -E \"^udf26|Setting up udf26|error|DKMS\" || true;
        for p in udf26fs mkudf26 udf26-unlock; do printf \"%s: \" \$p; \$p --version 2>&1 | head -1; done'"
scp -q "$UDF_VM:$R/$DEB" build-pkg/
ls -la build-pkg/"$DEB"
