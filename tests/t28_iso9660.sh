#!/bin/bash
# t28_iso9660.sh - the ISO 9660 reader (src/iso/iso9660.c, for the Android app)
# against images made by genisoimage: plain (level 1, 8.3 names), Joliet, Rock
# Ridge with deep directories (relocated; -D: kept deep without it), and a file over 4 GB (several
# extents, level 3, by xorriso). Every file's CRC and size is compared with the source tree.
set -u
cd "$(dirname "$0")/.."
W=${TMPDIR:-/tmp}/t28-iso.$$; mkdir -p "$W/src"; trap 'rm -rf "$W"' EXIT
pass=0 fail=0
ok() { if [ "$1" = 0 ]; then pass=$((pass + 1)); echo "  PASS  $2"; else fail=$((fail + 1)); echo "  FAIL  $2"; fi; }
O=build/obj
gcc -O2 -Wall -Werror -Iinclude -Iinclude/compat -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -o "$W/ls" tests/iso9660_ls.c \
    src/iso/iso9660.c $O/io/dev.o $O/io/mmc.o $O/io/bcache.o $(ls $O/core/*.o $O/crypt/*.o) -lpthread -lm 2> "$W/cc.log" ||
    { cat "$W/cc.log"; echo "build failed (run ./build.sh first)"; exit 1; }

# the source tree: names Joliet and Rock Ridge keep, deep directories, sizes around block edges
S=$W/src
mkdir -p "$S/Música/Año 2026" "$S/a/b/c/d/e/f/g/h/i/j" "$S/empty dir"
head -c 0 /dev/urandom > "$S/zero.bin"
for n in 1 2047 2048 2049 100000; do head -c $n /dev/urandom > "$S/size-$n.bin"; done
head -c 3000000 /dev/urandom > "$S/Música/Año 2026/canción con nombre largo de más de treinta y un caracteres.dat"
echo deep > "$S/a/b/c/d/e/f/g/h/i/j/deep file.txt"
for i in $(seq 1 300); do echo $i > "$S/a/many-$i.txt"; done
expected() {   # TRANSFORM: what each name looks like on that image (sed on the path)
    (cd "$S" && find . -type f | sed 's|^\./||' | sort | while read -r f; do
        printf '%s %s %s\n' "$(python3 -c 'import zlib,sys; print("%08x" % zlib.crc32(open(sys.argv[1],"rb").read()))' "$f")" \
            "$(stat -c %s "$f")" "$(echo "$f" | sed "$1")"; done) | sort -k3
}
check() {   # NAME IMAGE KIND SED
    "$W/ls" "$2" > "$W/out" 2>&1; local rc=$?
    head -1 "$W/out" | grep -q "^# $3" && ok 0 "$1: seen as $3" || ok 1 "$1: kind ($(head -1 "$W/out"))"
    [ $rc = 0 ] && ! grep -q FAIL "$W/out"; ok $? "$1: every file read, lookups agree"
    expected "$4" > "$W/exp"; grep -v '^#\|^LINK' "$W/out" | sort -k3 > "$W/got"
    diff "$W/exp" "$W/got" > "$W/diff"; ok $? "$1: $(wc -l < "$W/got") files, the same CRC and size as the source"
    [ -s "$W/diff" ] && head -5 "$W/diff"
}
G="genisoimage -quiet -V T28 -input-charset utf-8"
$G -D -J -joliet-long -o "$W/joliet.iso" "$S" 2>/dev/null; check Joliet "$W/joliet.iso" "ISO 9660, Joliet" 's|$||'
$G -R -o "$W/rock.iso" "$S" 2>/dev/null;             check "Rock Ridge" "$W/rock.iso" "ISO 9660, Rock Ridge" 's|$||'
$G -J -R -o "$W/both.iso" "$S" 2>/dev/null;          check "Rock Ridge + Joliet" "$W/both.iso" "ISO 9660, Rock Ridge" 's|$||'
# plain level 1: compare count and contents only (names are mangled to 8.3 by genisoimage)
$G -D -o "$W/plain.iso" "$S" 2>/dev/null
"$W/ls" "$W/plain.iso" > "$W/out" 2>&1; rc=$?
[ $rc = 0 ] && ! grep -q FAIL "$W/out"; ok $? "plain: every file read"
diff <(expected 's|$||' | cut -d' ' -f1,2 | sort) <(grep -v '^#' "$W/out" | cut -d' ' -f1,2 | sort) > /dev/null
ok $? "plain: the same contents ($(grep -vc '^#' "$W/out") files)"
# names in 8-bit code pages (Rock Ridge keeps the bytes as given): ISO-8859-1 read automatically
# (not UTF-8: taken as Windows-1252), CP437 when it is chosen (UDF_ISO_CS_CP437 = 7)
mkdir -p "$W/cs"; echo latin1 > "$W/cs/$(printf 'Espa\xf1a cami\xf3n.txt')"
$G -R -input-charset iso8859-1 -output-charset iso8859-1 -o "$W/latin1.iso" "$W/cs" 2>/dev/null
"$W/ls" "$W/latin1.iso" | grep -q ' España camión.txt$'; ok $? "ISO-8859-1 names, found automatically: $("$W/ls" "$W/latin1.iso" | grep -v '^#' | cut -d' ' -f3-)"
# (genisoimage converts Rock Ridge names only between its own 8-bit tables: from ISO-8859-1 names)
rm -rf "$W/cs"; mkdir -p "$W/cs"; echo dos > "$W/cs/$(printf 'A\xf1o \xf1and\xfa.txt')"
$G -R -input-charset iso8859-1 -output-charset cp437 -o "$W/cp437.iso" "$W/cs" 2>/dev/null
"$W/ls" "$W/cp437.iso" 7 | grep -q ' Año ñandú.txt$'; ok $? "CP437 names, when chosen: $("$W/ls" "$W/cp437.iso" 7 | grep -v '^#' | cut -d' ' -f3-)"
"$W/ls" "$W/cp437.iso" | grep -v '^#' | iconv -f utf-8 -t utf-8 > /dev/null; ok $? "CP437 names read automatically: still valid UTF-8"
# links (Rock Ridge SL; hard links share one extent): to files and folders, relative, absolute,
# with .., through another link, broken, in a loop, long (several SL components and a CE)
L=$W/links; mkdir -p "$L/folder/sub"; echo a > "$L/a.txt"; echo in > "$L/folder/inner.txt"
ln "$L/a.txt" "$L/hard-a.txt"; ln "$L/folder/inner.txt" "$L/hard-inner.txt"
ln -s a.txt "$L/soft-a.txt"; ln -s folder "$L/soft-folder"; ln -s ../a.txt "$L/folder/up-a.txt"
ln -s ../../folder/./inner.txt "$L/folder/sub/dots"; ln -s /etc/passwd "$L/absolute"
ln -s soft-folder/up-a.txt "$L/chain"; ln -s nowhere "$L/broken"; ln -s loop2 "$L/loop1"; ln -s loop1 "$L/loop2"
ln -s "$(printf 'd%.0s/' $(seq 1 60))$(printf 'x%.0s' $(seq 1 200))" "$L/long"
ln -s "ñandú/camión" "$L/ñ-link"
(cd "$L" && find . -type l | sed 's|^\./||' | sort | while read -r f; do echo "LINK $f -> $(readlink "$f")"; done) > "$W/exp-links"
cp "$W/exp-links" "$W/exp-links-all"
for mk in "genisoimage -quiet -R -input-charset utf-8" "xorriso -as mkisofs -quiet -R -J"; do
    t=${mk%% *}; $mk -o "$W/links-$t.iso" "$L" 2>/dev/null || { ok 1 "links ($t): no image"; continue; }
    cp "$W/exp-links-all" "$W/exp-links"
    "$W/ls" "$W/links-$t.iso" > "$W/out" 2>&1; rc=$?
    [ $rc = 0 ] && ! grep -q FAIL "$W/out"; ok $? "links ($t): every file and link read"
    grep '^LINK' "$W/out" | sort > "$W/got-links"
    # (genisoimage cuts a long target at 42 of its 60 components: the image holds no more; the kernel reads nothing)
    [ $t = genisoimage ] && sed -i '/^LINK long /d' "$W/got-links" "$W/exp-links"
    diff "$W/exp-links" "$W/got-links" > "$W/diff"; ok $? "links ($t): $(wc -l < "$W/got-links") soft links, the same targets"
    [ -s "$W/diff" ] && head -6 "$W/diff"
    f() { grep "^[0-9a-f]\{8\} [0-9]* $1\$" "$W/out" | cut -d' ' -f1,2; }
    [ -n "$(f a.txt)" ] && [ "$(f hard-a.txt)" = "$(f a.txt)" ] && [ "$(f hard-inner.txt)" = "$(f folder/inner.txt)" ]
    ok $? "links ($t): hard links read the same as their file"
done
# over 4 GB: a sparse file of 4.5 GB, in several extents (-iso-level 3)
mkdir -p "$W/big"; truncate -s 4800M "$W/big/big.img"; echo tail >> "$W/big/big.img"
# (genisoimage cannot: its -allow-limited-size only records the size modulo 4 GB; xorriso can)
if command -v xorriso > /dev/null && xorriso -as mkisofs -quiet -iso-level 3 -R -o "$W/big.iso" "$W/big" 2>/dev/null; then
    "$W/ls" "$W/big.iso" > "$W/out" 2>&1
    want=$(python3 -c 'import zlib,sys
c=0; f=open(sys.argv[1],"rb")
while True:
    b=f.read(1<<24)
    if not b: break
    c=zlib.crc32(b,c)
print("%08x %d big.img" % (c, __import__("os").path.getsize(sys.argv[1])))' "$W/big/big.img")
    grep -qx "$want" "$W/out"; ok $? "a file over 4 GB (several extents): $(grep big.img "$W/out")"
else
    echo "  (no xorriso here: a file over 4 GB not tried)"
fi
echo "== t28 ISO 9660: $pass passed, $fail failed =="
[ $fail = 0 ]
