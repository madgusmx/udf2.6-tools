#!/bin/sh
# install.sh - udf2.6-tools from this disc, on Linux:   sudo sh install.sh
#
# Debian 4 and later, and what descends from them (Ubuntu 20.04 and later, Kali...):
# the package, with apt, which brings what it needs from the network. Any
# other system: how to build it from the source, also here.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
deb=$(ls "$here"/LINUX/udf26_*_all.deb 2>/dev/null | tail -n 1)
src=$(ls "$here"/LINUX/udf26-*.tar.xz 2>/dev/null | tail -n 1)
echo "$(. /etc/os-release 2>/dev/null && echo "$PRETTY_NAME"), Linux $(uname -r), $(uname -m)"

from_source() {
    echo "$1"
    echo "Build it from the source (a C compiler, make and libfuse 3.2 or later, or 2.5):"
    echo
    echo "  tar xf '$src' && cd '$(basename "$src" .tar.xz)' && ./setup.sh"
    echo
    echo "Which systems are ready: https://github.com/madgusmx/udf2.6-tools"
    exit 1
}

case "$(uname -s)" in Linux) ;; *) echo "This script is for Linux; on Windows run setup.exe."; exit 1 ;; esac
command -v apt-get >/dev/null 2>&1 && command -v dpkg >/dev/null 2>&1 || from_source "There is no package for this system yet."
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
dpkg-query -W -f '${Status}\n' udf26 2>/dev/null | grep -q ' installed$' ||
    from_source "apt did not install the package: it found no way to bring what it needs."
echo
echo "Ready:  mkudf26 /dev/sr0   udf26fs /dev/sr0 /mnt   fsck.udf26 /dev/sr0   udf26top   (man udf26fs)"
