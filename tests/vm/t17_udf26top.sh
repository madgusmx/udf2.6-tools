#!/bin/bash
# t17_udf26top.sh - udf26top watching udf26fs and the udf26 module, in the
# test VM.
#  - udf26fs on an image while 300 MB are written: udf26top --once sees the
#    mount, its write speed, what is waiting and its messages;
#  - another user (nobody) is not let in;
#  - the module on an encrypted image (a packet device on a loop device):
#    udf26top --once sees the packet device and its counters;
#  - the full screen, captured in tmux with its colours (udf26top.ansi).
set -uo pipefail
BIN=/opt/udf-test/bin
WORK=/opt/udf-test/work/t17
KSRC=/opt/udf-test/kernel
pass=0 fail=0
ok()  { echo "  PASS  $*"; pass=$((pass + 1)); }
bad() { echo "  FAIL  $*"; fail=$((fail + 1)); }

mkdir -p "$WORK" && cd "$WORK" || exit 1
fusermount3 -uq f 2>/dev/null; umount -q k 2>/dev/null
mkdir -p f k
printf 'correct horse battery' > key
fusewait() { for i in $(seq ${1:-600}); do pgrep -x udf26fs >/dev/null || return 0; sleep 0.5; done; return 1; }
command -v tmux >/dev/null || apt-get -qq install -y tmux >/dev/null 2>&1

echo "== udf26fs"
rm -f a.img; "$BIN/mkudf26" -q -r 2.60 -l t17 a.img 400000
if "$BIN/udf26fs" -o commit=30 a.img f 2>fuse.err; then
    tmux kill-session -t t17 2>/dev/null
    command -v tmux >/dev/null && tmux new-session -d -s t17 -x 120 -y 40 "$BIN/udf26top"
    ( for i in $(seq 1 60); do head -c 10000000 /dev/urandom > f/file-$i; done ) &
    wp=$!
    sleep 3
    "$BIN/udf26top" --once > once.out 2>&1
    sed 's/^/        /' once.out
    grep -q "udf26fs pid .* on $WORK/f" once.out && ok "udf26top sees the udf26fs mount" || bad "mount not listed"
    grep -qE "write [0-9.]+ [KMG]?B/s" once.out && ok "speed and what is waiting shown" || bad "no speed line"
    su nobody -s /bin/sh -c "$BIN/udf26top --once" > nobody.out 2>&1
    grep -q "not allowed" nobody.out && ok "another user is not let in" || bad "nobody saw: $(head -2 nobody.out)"
    if command -v tmux >/dev/null; then
        sleep 3
        tmux capture-pane -t t17 -e -p > udf26top.ansi
        tmux kill-session -t t17
        grep -q "cache and what is left" udf26top.ansi && ok "the full screen draws (udf26top.ansi)" || bad "screen: $(head -3 udf26top.ansi)"
    fi
    wait $wp
    sync
    "$BIN/udf26top" --once > once2.out 2>&1
    grep -q "errors 0 " once2.out && ok "no errors counted: $(grep -m1 errors once2.out | sed 's/^ *//')" || bad "errors: $(grep errors once2.out)"
    fusermount3 -u f; fusewait
else
    bad "udf26fs: $(cat fuse.err)"
fi

echo "== the module: a packet device on an encrypted image"
modprobe crc-itu-t 2>/dev/null; rmmod udf26 2>/dev/null
rm -f e.img; "$BIN/mkudf26" -q --encrypt --key-file key --argon-memory 128 -r 2.60 -l t17e e.img 200000
if make -C "$KSRC" >build.log 2>&1 && insmod "$KSRC/udf26.ko"; then
    if "$BIN/udf26-unlock" --key-file key e.img k 2>mnt.err; then
        ( for i in $(seq 1 10); do head -c 10000000 /dev/urandom > k/file-$i; done; sync ) &
        wp=$!
        sleep 2
        cat /sys/class/pktwrite/stats | sed 's/^/        /'
        "$BIN/udf26top" --once > konce.out 2>&1
        sed 's/^/        /' konce.out
        grep -q "^pktwrite[0-9]*: on loop" konce.out && ok "udf26top sees the packet device" || bad "packet device not listed"
        wait $wp
        umount k
    else
        bad "udf26-unlock: $(cat mnt.err)"
    fi
    sleep 1; rmmod udf26
else
    bad "module build/load"
fi
rm -f a.img e.img
echo "== t17 udf26top: $pass passed, $fail failed =="
[ "$fail" -eq 0 ]
