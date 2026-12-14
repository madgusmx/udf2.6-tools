#!/bin/sh
# install.sh - udf2.6-tools from this disc, on Linux:   sudo sh install.sh
#
# Debian 3.1 and later, and what descends from them (Ubuntu 20.04 and later, Kali...):
# the package, with apt, which brings what it needs from the network. Any
# other system (SuSE, openSUSE...): built here from the source, also on this
# disc, with the compiler and the kernel sources of that system's own discs.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
deb=$(ls "$here"/LINUX/udf26_*_all.deb 2>/dev/null | tail -n 1)
src=$(ls "$here"/LINUX/udf26-*.tar.gz 2>/dev/null | tail -n 1)
name=$([ -r /etc/os-release ] && . /etc/os-release && echo "$PRETTY_NAME" || sed -n 1p /etc/SuSE-release 2>/dev/null || true)
echo "${name:-Unknown system}, Linux $(uname -r), $(uname -m)"

from_source() {
    echo "$1"
    [ -n "$src" ] || { echo "The source is not on this disc either."; exit 1; }
    [ "$(id -u)" = 0 ] || { echo "It is built from the source, as root: su -c \"sh '$here/install.sh'\""; exit 1; }
    kdir=/lib/modules/$(uname -r)/build
    missing=
    for c in gcc make; do command -v $c >/dev/null 2>&1 || missing="$missing $c"; done
    # SuSE 8.0: the module with its gcc 2.95, the programs with the 3.0 of another package
    case $(gcc -dumpversion 2>/dev/null) in 2.*) [ -x /opt/experimental/bin/gcc ] || missing="$missing gcc30" ;; esac
    [ -e /usr/include/stdio.h ] || missing="$missing glibc-devel"
    [ -e "$kdir/Makefile" ] || missing="$missing kernel-source"
    if [ -n "$missing" ]; then
        echo "To build it, this is missing:$missing"
        if [ -x /sbin/yast ]; then echo "It is on the discs of the system:  yast -i$missing"; fi
        case "$missing" in *kernel-source*) echo "(the sources, or headers, of the running kernel, $(uname -r))" ;; esac
        exit 1
    fi
    work=/usr/src/$(basename "$src" .tar.gz)
    echo "Building it from the source, in $work (some minutes in an old machine)..."
    mkdir -p "$work"
    gzip -dc "$src" | tar -C /usr/src -xf -
    if ! make -C "$work" PACKAGE=1 PREFIX=/usr/local install >"$work/install.log" 2>&1; then
        tail -n 20 "$work/install.log"; echo "The programs did not build (log: $work/install.log)"; exit 1
    fi
    if make -C "$work/kernel" install >"$work/module.log" 2>&1; then
        modprobe udf26 2>/dev/null || true
        module=1
    else
        module=
        echo "The kernel module did not build (log: $work/module.log)"
    fi
    echo
    if [ -x "$work/build/bin/udf26fs" ]; then
        echo "Ready:  mkudf26 /dev/sr0   udf26fs /dev/sr0 /mnt   fsck.udf26 /dev/sr0   (man udf26fs)"
    elif [ -n "$module" ]; then
        echo "No libfuse here, or an old one: discs are mounted by the kernel module."
    else
        echo "Neither libfuse nor the module: only the tools (mkudf26, fsck.udf26, udf-inspect)."; exit 1
    fi
    [ -z "$module" ] || echo "Ready:  mkudf26 /dev/sr0   mount -t udf26 /dev/sr0 /mnt   fsck.udf26 /dev/sr0"
    echo "To remove it:  make -C $work uninstall; rm /lib/modules/$(uname -r)/extra/udf26.*"
    exit 0
}

case "$(uname -s)" in Linux) ;; *) echo "This script is for Linux; on Windows run setup.exe."; exit 1 ;; esac
command -v apt-get >/dev/null 2>&1 && command -v dpkg >/dev/null 2>&1 || from_source "There is no package for this system: it is built here."
[ -n "$deb" ] || from_source "The package is not on this disc."
[ "$(id -u)" = 0 ] || { echo "It takes root: sudo sh '$here/install.sh'"; exit 1; }
fuse=$(apt-cache policy libfuse3-dev 2>/dev/null | sed -n 's/^  Candidate: //p;s/^  Candidato: //p')
if [ -n "$fuse" ] && [ "$fuse" != "(none)" ] && dpkg --compare-versions "$fuse" lt 3.2; then
    from_source "This system's libfuse ($fuse) is older than the package needs (3.2)."
fi
# apt reads the package as another user, who may not reach a desktop's mount
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
chmod 755 "$tmp"; cp "$deb" "$tmp/"
if dpkg --compare-versions "$(dpkg-query -W -f '${Version}' apt)" ge 1.1; then
    apt-get install -y "$tmp/$(basename "$deb")"
else                                    # Debian 8 and older: apt takes no files; what the package lacks, after it
    dpkg --unpack "$tmp/$(basename "$deb")"
    apt-get install -y -f
fi
dpkg -s udf26 2>/dev/null | grep -q '^Status: .* installed$' ||
    from_source "apt did not install the package: it found no way to bring what it needs."
echo
echo "Ready:  mkudf26 /dev/sr0   udf26fs /dev/sr0 /mnt   fsck.udf26 /dev/sr0   udf26top   (man udf26fs)"
