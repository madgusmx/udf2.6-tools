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
[ -f "$here/install-fuse2.sh" ] && . "$here/install-fuse2.sh" || fuse2() { return 0; }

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
    # no libfuse, or no FUSE in the kernel (Linux 2.4.18 to 2.6.13): FUSE 2 from this disc, udf26fs with it
    [ -x "$work/build/bin/udf26fs" ] || ! fuse2 || ! command -v udf26fs > /dev/null 2>&1 || cp "$(command -v udf26fs)" "$work/build/bin/udf26fs"
    if [ -x "$work/build/bin/udf26fs" ]; then
        echo "Ready:  mkudf26 /dev/sr0   udf26fs /dev/sr0 /mnt   fsck.udf26 /dev/sr0   (man udf26fs)"
    elif [ -n "$module" ]; then
        echo "No libfuse here, or an old one: discs are mounted by the kernel module."
    else
        echo "Neither libfuse nor the module: only the tools (mkudf26, fsck.udf26, udf-inspect)."; exit 1
    fi
    [ -z "$module" ] || echo "Ready:  mkudf26 /dev/sr0   mount -t udf26 /dev/sr0 /mnt   fsck.udf26 /dev/sr0"
    # SuSE 7.3 to 8.2: Linux 2.4.37 (k_retro24) beside their own kernel, with FUSE and udf26 for it
    case $(uname -r) in 2.4.*) if [ -f /etc/SuSE-release ] && command -v rpm > /dev/null 2>&1 && ls "$here"/LINUX/SUSE-7.0/k_retro24-*.rpm > /dev/null 2>&1; then
        case $(uname -r) in 2.4.19*|2.4.20*)
            # SuSE 8.1 and 8.2: their kernel's USB storage loses a writer after an error (no host reset): Linux 2.4.37
            # as well, booted by default (what was installed for this kernel stays); --kernel-no-default keeps it
            echo "SuSE 8.1 and 8.2: Linux 2.4.37 (k_retro24) as well, as their kernel's USB storage loses a writer after an error."
            old_suse || true ;;
        esac
        if [ -x "$work/build/bin/udf26fs" ]; then
            echo "Optional:  sh '$here/install.sh' --k24   adds Linux 2.4.37 (k_retro24), with udf26 and FUSE, booted by"
            echo "  default (add --kernel-no-default to keep this system's kernel as the default)"
        else
            echo "To write write-once discs with udf26fs here:  sh '$here/install.sh' --k24   adds Linux 2.4.37 (k_retro24),"
            echo "  which has FUSE, booted by default (--kernel-no-default: this system's kernel stays it); or use udf26-tools"
        fi
    fi ;; esac
    echo "To check it on a real disc:  udf26-test /dev/sr0   (it erases a rewritable disc; --help)"
    echo "To remove it:  make -C $work uninstall; rm /lib/modules/$(uname -r)/extra/udf26.*"
    exit 0
}

# SuSE 7.0 to 5.3 with their own kernel (Linux 2.0 and 2.2, i386): the package of the running kernel,
# its udf26 module built for it, from LINUX/SUSE-NATIVE; another 2.0 or 2.2 kernel gets the package of its
# series, and udf26-build-module makes the module for it. Nothing to boot. (rpm, or the .tar.gz's install.sh)
native_suse() {
    [ "$(id -u)" = 0 ] || { echo "It takes root: su -c \"sh '$here/install.sh'\""; exit 1; }
    k=$(uname -r); other=
    case $k in
        2.0.35) n=53 ;; 2.0.36) n=60 ;; 2.2.7) n=61 ;; 2.2.14) n=64 ;; 2.2.16) n=70 ;;
        2.0.*) n=60; other=1 ;; 2.2.*) n=70; other=1 ;;
        *) return 1 ;;
    esac
    dir=$here/LINUX/SUSE-NATIVE
    rpmf=$(ls "$dir"/udf26-suse$n-*.rpm 2>/dev/null | head -n 1)
    tgz=$(ls "$dir"/udf26-suse$n-*.tar.gz 2>/dev/null | head -n 1)
    [ -n "$rpmf$tgz" ] || return 1
    echo "Linux $k: installing udf26-suse$n (the udf26 module and the programs for this system's own kernel)..."
    if [ -n "$rpmf" ] && command -v rpm > /dev/null 2>&1; then
        # (--replacefiles: udf26-k24, if there, brings the same programs)
        rpm -Uvh --replacefiles "$rpmf" || rpm -q udf26-suse$n > /dev/null ||
            { echo "rpm could not install it (on a damaged rpm database: rpm --rebuilddb, then again)"; exit 1; }
    else
        [ -n "$tgz" ] || { echo "There is no rpm here, and no .tar.gz of udf26-suse$n on this disc."; exit 1; }
        t=/var/tmp/udf26-install.$$; rm -rf "$t"; mkdir -p "$t"
        (cd "$t" && gzip -dc "$tgz" | tar xf - && sh */install.sh) || { echo "install.sh of udf26-suse$n failed"; exit 1; }
        rm -rf "$t"
    fi
    echo
    if [ -n "$other" ]; then
        echo "Its module is for another kernel than Linux $k: build the one for this kernel now with"
        echo "    udf26-build-module"
        echo "(it needs gcc, make, binutils and this kernel's source; it says what is missing, and can open YaST)."
    else
        echo "Ready:  insmod udf26   (once per boot), then:"
    fi
    echo "  mkudf26 /dev/scd0   mount.udf26 /dev/scd0 /mnt   fsck.udf26 /dev/scd0   udf26-test /dev/scd0"
    echo "An IDE (ATAPI) writer needs hdX=ide-scsi max_scsi_luns=1 at boot, and modprobe ide-scsi sg (README)."
    echo "Linux 2.4 for these systems is on this disc as well (LINUX/SUSE-5.3, -6.1, -6.4, -7.0: k_retro24, udf26-k24)."
    exit 0
}

# SuSE 5.3 to 7.0 on Linux 2.4 (k_retro24): the udf26 module for that kernel. The packages on this disc
# The packages on this disc bring a Linux 2.4 for them (k_retro24, also for a 486 without FPU) and the
# udf26 module and tools for it (udf26-k24), built with each system's own rpm.
# k_retro24 as the default boot entry (unless --kernel-no-default): LILO's default = linux24, or GRUB's
# default N at the entry linux24. The system's own kernel stays in the menu.
k24_default() {
    if [ -f /etc/lilo.conf ]; then
        cp /etc/lilo.conf /etc/lilo.conf.k24-default-before
        awk 'BEGIN { print "default = linux24" }
             /^[ \t]*(image|other)[ \t]*=/ { entries = 1 }
             !entries && /^[ \t]*default[ \t]*=/ { next } { print }' /etc/lilo.conf.k24-default-before > /etc/lilo.conf &&
            /sbin/lilo > /dev/null && return 0
        cp /etc/lilo.conf.k24-default-before /etc/lilo.conf; /sbin/lilo > /dev/null 2>&1; return 1
    elif [ -f /boot/grub/menu.lst ]; then
        n=$(awk '$1 == "title" { if ($2 == "linux24") { print i; exit } i++ }' /boot/grub/menu.lst)
        [ -n "$n" ] || return 1
        # the menu as it was, kept once (for --kernel-no-default); SuSE 8.2's sed has no -i
        [ -f /boot/grub/menu.lst.k24-default-before ] || cp /boot/grub/menu.lst /boot/grub/menu.lst.k24-default-before
        cp /boot/grub/menu.lst /boot/grub/menu.lst.k24
        awk -v n="$n" 'BEGIN { print "default " n } $1 == "default" { next } { print }' \
            /boot/grub/menu.lst.k24 > /boot/grub/menu.lst && rm -f /boot/grub/menu.lst.k24
        return 0
    fi
    return 1
}

# --kernel-no-default after an install that made linux24 the default: the menu as it was before
k24_undefault() {
    if [ -f /etc/lilo.conf ] && grep -q '^default = linux24$' /etc/lilo.conf; then
        grep -v '^default = linux24$' /etc/lilo.conf > /etc/lilo.conf.k24 && cat /etc/lilo.conf.k24 > /etc/lilo.conf &&
            rm -f /etc/lilo.conf.k24 && /sbin/lilo > /dev/null
    elif [ -f /boot/grub/menu.lst.k24-default-before ]; then
        d=$(awk '$1 == "default" { print; exit }' /boot/grub/menu.lst.k24-default-before)
        awk -v d="${d:-default 0}" '$1 == "default" { print d; next } { print }' /boot/grub/menu.lst > /boot/grub/menu.lst.k24 &&
            cat /boot/grub/menu.lst.k24 > /boot/grub/menu.lst && rm -f /boot/grub/menu.lst.k24
    fi
}

old_suse() {
    [ "$(id -u)" = 0 ] || { echo "It takes root: su -c \"sh '$here/install.sh'\""; exit 1; }
    case $(rpm --version 2>/dev/null | sed 's/.* //') in
        2.4.*) d=5.3 ;; 2.5.*) d=6.1 ;; 3.0.*) d=7.0 ;; *) return 1 ;;
    esac
    # SuSE 6.4 has the rpm 3.0 of 7.0: its own packages, built with its own rpm, when the disc has them
    grep -q ' 6\.4' /etc/SuSE-release 2>/dev/null && [ -d "$here/LINUX/SUSE-6.4" ] && d=6.4
    dir=$here/LINUX/SUSE-$d
    ls "$dir"/k_retro24-*.rpm "$dir"/udf26-k24-*.rpm > /dev/null 2>&1 || return 1
    echo "SuSE with the rpm of SuSE $d: installing Linux 2.4 (k_retro24) and udf26 for it (udf26-k24)..."
    rc=0; rpm -Uvh --replacefiles "$dir"/k_retro24-*.rpm "$dir"/udf26-k24-*.rpm || rc=$?
    # rpm 3.0 crashes on a damaged database (seen on SuSE 7.3): rebuilt, and once more
    if [ $rc -ge 128 ]; then
        echo "rpm crashed: its database is rebuilt (rpm --rebuilddb), and the packages installed again..."
        rpm --rebuilddb && rpm -Uvh --replacefiles "$dir"/k_retro24-*.rpm "$dir"/udf26-k24-*.rpm || true
    fi
    rpm -q k_retro24 udf26-k24 > /dev/null 2>&1 ||
        { echo "rpm could not install them (on a damaged rpm database: rpm --rebuilddb, then again)"; exit 1; }
    # FUSE for Linux 2.4 (built for k_retro24, on this disc): udf26fs writes write-once discs too
    fuse2 2.4.37.11-retro || true
    echo
    [ -z "$nodefault" ] || k24_undefault
    if [ -z "$nodefault" ] && k24_default; then
        echo "Ready. Restart: Linux 2.4.37 (linux24) now boots by default; the system's own kernel stays in the"
        echo "  boot menu (linux). To keep the system's kernel as the default: sh install.sh --k24 --kernel-no-default"
    elif [ -f /etc/lilo.conf ]; then
        echo "Ready. Restart and type linux24 at the LILO prompt (or put default = linux24 in /etc/lilo.conf, then lilo)."
    else
        echo "Ready. Restart and choose linux24 in the GRUB menu."
    fi
    echo "There:  mkudf26 /dev/sr0   mount.udf26 /dev/sr0 /mnt   fsck.udf26 /dev/sr0   udf26-test /dev/sr0"
    if [ -f /etc/lilo.conf ]; then
        echo "An IDE (ATAPI) writer needs hdX=ide-scsi in that entry's append line to be /dev/sr0 (README)."
    else
        echo "An IDE (ATAPI) writer needs hdX=ide-scsi at the end of that entry's kernel line to be /dev/sr0 (README)."
    fi
    exit 0
}

case "$(uname -s)" in Linux) ;; *) echo "This script is for Linux; on Windows run setup.exe."; exit 1 ;; esac
# --k24: Linux 2.4.37 (k_retro24) and udf26 for it, also on a SuSE whose own kernel works (7.3 to 8.2);
# --kernel-no-default: k_retro24 only as a second entry, the system's kernel staying the default
k24=; nodefault=
for a in "$@"; do
    case $a in
        --k24) k24=1 ;;
        --kernel-no-default) nodefault=1 ;;
        *) echo "install.sh: unknown option $a (--k24, --kernel-no-default)"; exit 2 ;;
    esac
done
if [ -n "$k24" ]; then
    command -v rpm > /dev/null 2>&1 && old_suse
    echo "k_retro24 is for SuSE Linux 5.3 to 8.2 (with rpm and the packages of LINUX/SUSE-*)."; exit 1
fi
case "$(uname -r)-$(uname -m)" in
    2.0.*-i?86|2.2.*-i?86) native_suse || { command -v rpm > /dev/null 2>&1 && old_suse; } ;;
    2.4.37.11-retro-i?86) command -v rpm > /dev/null 2>&1 && old_suse ;;
esac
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
# Debian 3.1 (Linux 2.4.27 and 2.6.8) has no FUSE the package can use: FUSE 2 from this disc
fuse2 || true
echo
echo "Ready:  mkudf26 /dev/sr0   udf26fs /dev/sr0 /mnt   fsck.udf26 /dev/sr0   udf26top   (man udf26fs)"
echo "To check it on a real disc:  udf26-test /dev/sr0   (it erases a rewritable disc; --help)"
