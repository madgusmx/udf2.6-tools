# install-fuse2.sh - sourced by install.sh: FUSE 2 where the kernel has none (Linux 2.4.18 to 2.6.13), so that
# udf26fs runs there too (it writes every disc, write-once ones included; the kernel module of those kernels
# only reads write-once discs).
#
#   fuse2 [KERNEL]   (default: the running one) the FUSE kernel module for KERNEL: the one built for it on this
#           disc (LINUX/FUSE2/modules/KERNEL: k_retro24, Debian 3.1's 2.4.27-3-* and 2.6.8-4-*), or else, for
#           the running kernel, built here from LINUX/FUSE2/fuse-2.5.3.tar.gz with gcc and the kernel's
#           sources; /dev/fuse; and, where there is no udf26fs, the one on this disc (static, with libfuse
#           2.5.3) and its fusermount (static, setuid). A KERNEL that is not running (k_retro24 installed
#           from the system's own kernel) gets its module, loaded when it boots.
#           Returns 1, saying why, when it cannot; the rest of udf2.6-tools works without it.
#
# Part of udf2.6-tools. License: GPL-3.0 (FUSE 2.5.3: GPL-2 and LGPL-2, its source is in LINUX/FUSE2).

fuse2_dir=$here/LINUX/FUSE2

# 0 when KERNEL needs FUSE from here: Linux 2.4.18 to 2.6.13 without fuse
fuse2_needed() {
    if [ "$1" = "$(uname -r)" ]; then
        grep -qw fuse /proc/filesystems 2> /dev/null && return 1
        modprobe fuse > /dev/null 2>&1 && grep -qw fuse /proc/filesystems 2> /dev/null && return 1
    fi
    set -- $(echo "$1" | sed 's/[^0-9]/ /g')
    [ "${1:-0}" = 2 ] || return 1
    case "${2:-0}" in
        4) [ "${3:-0}" -ge 18 ] ;;
        6) [ "${3:-0}" -le 13 ] ;;
        *) return 1 ;;
    esac
}

fuse2_depmod() {
    if [ -x /lib/modutils-2.4/depmod ] && [ -f /boot/System.map-$1 ]; then     # k_retro24's own modutils
        /lib/modutils-2.4/depmod -a -F /boot/System.map-$1 $1
    elif [ "$1" = "$(uname -r)" ]; then
        depmod -a > /dev/null 2>&1 || true
    else
        depmod -a $1 > /dev/null 2>&1 || true
    fi
}

# build the module here for the running kernel KERNEL: gcc, make and its sources; prints the module's path
# (messages: stderr)
fuse2_build() {
    kd=/lib/modules/$1/build; [ -e "$kd/Makefile" ] || kd=/usr/src/linux
    missing=
    for c in gcc make; do command -v $c > /dev/null 2>&1 || missing="$missing $c"; done
    [ -e "$kd/Makefile" ] || missing="$missing kernel-source"
    if [ -n "$missing" ]; then
        echo >&2 "FUSE: there is no module on this disc for Linux $1, and to build it this is missing:$missing"
        [ -x /sbin/yast ] && echo >&2 "  It is on the discs of the system:  yast -i$missing"
        return 1
    fi
    w=/usr/src/fuse-2.5.3
    echo >&2 "FUSE: building its kernel module for Linux $1, in $w..."
    rm -rf "$w"; gzip -dc "$fuse2_dir/fuse-2.5.3.tar.gz" | tar -C /usr/src -xf -
    # Linux 2.4 before 2.4.20 (no alloc_inode): fuse-2.4-antiguo.diff (it changes nothing for the others);
    # with this system's patch, or the static one of this disc
    p=$(command -v patch 2> /dev/null || echo "$fuse2_dir/bin/patch")
    if ! (cd /usr/src && "$p" -s -p1 < "$fuse2_dir/fuse-2.4-antiguo.diff"); then
        echo >&2 "FUSE: fuse-2.4-antiguo.diff did not apply"; return 1
    fi
    if ! (cd "$w/kernel" && ./configure --enable-kernel-module --with-kernel="$kd" && make) > "$w/module.log" 2>&1; then
        tail -n 15 "$w/module.log" >&2
        echo >&2 "FUSE: the module did not build for Linux $1 (log: $w/module.log): udf26-tools writes discs there"
        return 1
    fi
    ls "$w"/kernel/fuse.ko "$w"/kernel/fuse.o 2> /dev/null | head -n 1
}

fuse2() {
    k=${1:-$(uname -r)}
    fuse2_needed "$k" || return 0
    [ -d "$fuse2_dir" ] || { echo "FUSE: not on this disc"; return 1; }
    m=$(ls "$fuse2_dir/modules/$k"/fuse.ko "$fuse2_dir/modules/$k"/fuse.o 2> /dev/null | head -n 1)
    if [ -n "$m" ]; then
        echo "FUSE: installing its kernel module, built for Linux $k"
    elif [ "$k" = "$(uname -r)" ]; then
        m=$(fuse2_build "$k" | tail -n 1)
        [ -n "$m" ] && [ -f "$m" ] || return 1
    else
        echo "FUSE: there is no module on this disc for Linux $k"; return 1
    fi
    mkdir -p /lib/modules/$k/extra
    cp "$m" /lib/modules/$k/extra/
    fuse2_depmod "$k"
    if [ "$k" = "$(uname -r)" ]; then
        modprobe fuse || { echo "FUSE: the module does not load on Linux $k (dmesg says why)"; return 1; }
    fi
    # loaded on first use of /dev/fuse, and at every boot on Debian
    if [ -f /etc/modules ] && ! grep -qx fuse /etc/modules; then echo fuse >> /etc/modules; fi
    for c in /etc/modules.conf /etc/conf.modules; do
        if [ -f $c ] && ! grep -q 'char-major-10-229' $c; then echo 'alias char-major-10-229 fuse' >> $c; fi
    done
    [ -c /dev/fuse ] || mknod -m 666 /dev/fuse c 10 229
    chmod 666 /dev/fuse
    # the programs: udf26fs built here or by the package wins; else the static ones of this disc
    bin=$(dirname "$(command -v mkudf26 2> /dev/null || echo /usr/bin/mkudf26)")
    if ! command -v udf26fs > /dev/null 2>&1; then
        install -m 755 "$fuse2_dir/bin/udf26fs" "$bin/udf26fs"
        echo "FUSE: udf26fs (static, libfuse 2.5.3) in $bin"
    fi
    if ! command -v fusermount > /dev/null 2>&1; then
        install -m 4755 "$fuse2_dir/bin/fusermount" "$bin/fusermount"
    fi
    echo "FUSE: ready for Linux $k: udf26fs writes every disc there (mount.udf26 /dev/sr0 /mnt)"
    return 0
}
