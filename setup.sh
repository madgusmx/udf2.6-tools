#!/bin/bash
# setup.sh - install udf2.6-tools: whatever is missing to build it, the
# build itself, the programs and the mount helpers.
#
#   sudo ./setup.sh                  build (if needed) and install
#   sudo ./setup.sh --transparent    ... and take over every UDF mount (see below)
#   sudo ./setup.sh --uninstall      remove what setup.sh installed
#   ./setup.sh --check               only report what is installed / missing
#
# Options: --prefix DIR (default /usr/local), --no-deps (install no packages).
#
# What it installs:
#   PREFIX/bin/udf26fs, mkudf26, udf-drive, udf-inspect, the manual pages,
#   /sbin/mount.udf26 and /sbin/umount.fuse.udf26 ("mount -t udf26"; umount
#   waits until every change is on the medium).
#
# --transparent also installs /sbin/mount.udf, as ntfs-3g does for NTFS:
# every UDF mount (mount -t udf, /etc/fstab, a disc inserted on the desktop)
# then goes through udf26fs, and falls back to the kernel's udf driver for a
# volume udf26fs cannot mount. --uninstall restores the kernel driver.
#
# The kernel module (udf26, via DKMS) does not exist yet; when it does,
# setup.sh will also install DKMS and the kernel headers it needs.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
cd "$ROOT"
PREFIX=/usr/local MODE=install DEPS=1 TRANSPARENT=0
while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) PREFIX="$2"; shift ;;
        --transparent) TRANSPARENT=1 ;;
        --uninstall) MODE=uninstall ;;
        --check) MODE=check ;;
        --no-deps) DEPS=0 ;;
        -h|--help) sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "setup.sh: unknown option '$1' (see --help)" >&2; exit 2 ;;
    esac
    shift
done
SBIN=/sbin
BINS="udf26fs mkudf26 udf-drive udf-inspect udf26-tools"
TOOLS_CMDS="ls cat cp add find mkdir rm rmdir mv df info"    # udf26-tools acts by the name it is called with
ok()   { echo "  ok    $*"; }
todo() { echo "  --    $*"; }
die()  { echo "setup.sh: $*" >&2; exit 1; }
need_root() { [ "$(id -u)" -eq 0 ] || die "run it as root (sudo $0 $*)"; }

# --------------------------------------------------------------------------
# packages
pm() {
    if command -v apt-get >/dev/null; then echo apt
    elif command -v dnf >/dev/null; then echo dnf
    elif command -v zypper >/dev/null; then echo zypper
    elif command -v pacman >/dev/null; then echo pacman
    else echo none; fi
}
missing_deps() {
    local m=""
    command -v gcc >/dev/null || m="$m gcc"
    command -v make >/dev/null || m="$m make"
    command -v pkg-config >/dev/null || m="$m pkg-config"
    pkg-config --atleast-version=3.2 fuse3 2>/dev/null || pkg-config --atleast-version=2.5 fuse 2>/dev/null || m="$m libfuse3-dev"
    command -v fusermount3 >/dev/null || command -v fusermount >/dev/null || m="$m fuse3"
    echo "$m"
}
install_deps() {
    local m; m=$(missing_deps)
    [ -z "$m" ] && { ok "build dependencies present"; return 0; }
    [ $DEPS -eq 1 ] || die "missing:$m (and --no-deps given)"
    echo "  ...   installing:$m"
    case "$(pm)" in
        apt)    apt-get update -qq && { DEBIAN_FRONTEND=noninteractive apt-get install -y -qq build-essential pkg-config libfuse3-dev fuse3 ||
                DEBIAN_FRONTEND=noninteractive apt-get install -y -qq build-essential pkg-config libfuse-dev fuse; } ;;
        dnf)    dnf install -y -q gcc make pkgconf-pkg-config fuse3-devel fuse3 ;;
        zypper) zypper -n -q install gcc make pkg-config fuse3-devel fuse3 ;;
        pacman) pacman -S --needed --noconfirm gcc make pkgconf fuse3 ;;
        *)      die "no known package manager; install:$m" ;;
    esac || die "package installation failed"
    m=$(missing_deps)
    [ -z "$m" ] || die "still missing:$m"
    ok "build dependencies installed"
}

# --------------------------------------------------------------------------
build() {
    if ./build.sh --check >/dev/null 2>&1; then
        ok "build is up to date"
    else
        echo "  ...   building"
        ./build.sh || die "the build failed (see above)"
    fi
}

install_all() {
    local b
    install -d "$PREFIX/bin" "$PREFIX/share/man/man8"
    install -m 755 build/bin/udf26fs "$PREFIX/bin/"
    for b in mkudf26 udf-drive udf-inspect udf26-tools; do install -m 755 "build/bin/tools/$b" "$PREFIX/bin/"; done
    for b in $TOOLS_CMDS; do ln -sf udf26-tools "$PREFIX/bin/udf26-$b"; done
    install -m 755 tools/udf26-test "$PREFIX/bin/udf26-test"
    install -D -m 755 tools/mc/udf26 "$PREFIX/share/udf26/mc/udf26"
    # where mc looks for its extfs helpers (Debian: /usr/lib/mc/extfs.d), if mc is here
    MCX=$(mc -F 2>/dev/null | sed -n 's/^[[:space:]]*extfs.d:[[:space:]]*//p' | head -1)
    if [ -n "$MCX" ] && [ -d "$MCX" ]; then
        install -m 755 tools/mc/udf26 "$MCX/udf26"
        ok "Midnight Commander: cd /dev/sr0/udf26:// ($MCX/udf26)"
    fi
    install -m 644 man/udf26fs.8 man/mkudf26.8 man/udf26-tools.8 "$PREFIX/share/man/man8/"
    install -m 755 tools/mount.udf26 "$SBIN/mount.udf26"
    install -m 755 tools/umount.udf26 "$SBIN/umount.fuse.udf26"
    install -m 755 build/bin/tools/fsck.udf26 "$SBIN/fsck.udf26"
    install -m 644 man/fsck.udf26.8 "$PREFIX/share/man/man8/"
    ok "installed in $PREFIX, mount helpers and fsck.udf26 in $SBIN"
    if [ $TRANSPARENT -eq 1 ]; then
        if [ -e "$SBIN/mount.udf" ] && [ "$(readlink "$SBIN/mount.udf")" != mount.udf26 ]; then
            die "$SBIN/mount.udf exists and is not ours; not replacing it"
        fi
        ln -sf mount.udf26 "$SBIN/mount.udf"
        [ -e "$SBIN/fsck.udf" ] || ln -s fsck.udf26 "$SBIN/fsck.udf"
        ok "transparent: every UDF mount now goes through udf26fs ($SBIN/mount.udf)"
    fi
    command -v mandb >/dev/null && mandb -q 2>/dev/null
    return 0
}

uninstall_all() {
    local b
    for b in $BINS udf26-test; do rm -f "$PREFIX/bin/$b"; done
    for b in $TOOLS_CMDS; do rm -f "$PREFIX/bin/udf26-$b"; done
    rm -rf "$PREFIX/share/udf26/mc"
    MCX=$(mc -F 2>/dev/null | sed -n 's/^[[:space:]]*extfs.d:[[:space:]]*//p' | head -1)
    [ -n "$MCX" ] && cmp -s tools/mc/udf26 "$MCX/udf26" 2>/dev/null && rm -f "$MCX/udf26"
    rm -f "$PREFIX/share/man/man8/udf26fs.8" "$PREFIX/share/man/man8/mkudf26.8"
    [ "$(readlink "$SBIN/mount.udf" 2>/dev/null)" = mount.udf26 ] && rm -f "$SBIN/mount.udf"
    [ "$(readlink "$SBIN/fsck.udf" 2>/dev/null)" = fsck.udf26 ] && rm -f "$SBIN/fsck.udf"
    rm -f "$SBIN/mount.udf26" "$SBIN/umount.fuse.udf26" "$SBIN/fsck.udf26" "$PREFIX/share/man/man8/fsck.udf26.8"
    ok "removed; UDF mounts use the kernel driver again"
}

check() {
    local m b; m=$(missing_deps)
    [ -z "$m" ] && ok "build dependencies" || todo "missing:$m"
    ./build.sh --check >/dev/null 2>&1 && ok "build up to date" || todo "not built (or out of date)"
    for b in $BINS; do [ -x "$PREFIX/bin/$b" ] && ok "$PREFIX/bin/$b" || todo "$PREFIX/bin/$b"; done
    [ -x "$SBIN/mount.udf26" ] && ok "$SBIN/mount.udf26" || todo "$SBIN/mount.udf26"
    [ -x "$SBIN/umount.fuse.udf26" ] && ok "$SBIN/umount.fuse.udf26" || todo "$SBIN/umount.fuse.udf26"
    [ "$(readlink "$SBIN/mount.udf" 2>/dev/null)" = mount.udf26 ] && ok "transparent (mount -t udf -> udf26fs)" ||
        todo "not transparent (mount -t udf uses the kernel driver; --transparent)"
}

case $MODE in
    check) check ;;
    uninstall) need_root --uninstall; uninstall_all ;;
    install)
        need_root
        install_deps
        # build as the owner of the tree, not as root
        if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
            sudo -u "$SUDO_USER" ./build.sh --check >/dev/null 2>&1 && ok "build is up to date" ||
                { echo "  ...   building"; sudo -u "$SUDO_USER" ./build.sh || die "the build failed (see above)"; }
        else
            build
        fi
        install_all
        echo
        echo "Ready: udf26fs DEVICE DIR, or mount -t udf26 DEVICE DIR$( [ $TRANSPARENT -eq 1 ] && echo ', or any UDF mount')."
        ;;
esac
