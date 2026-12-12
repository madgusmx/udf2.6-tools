#!/bin/bash
# build-win.sh - the Windows programs, cross-compiled with mingw-w64:
#
#   scripts/build-win.sh [x64|x86]     (default x64)  ->  build/win-ARCH/*.exe
#
# Static executables (no DLLs of mingw). Needs the mingw-w64 posix
# toolchain (Debian: gcc-mingw-w64-x86-64-posix, gcc-mingw-w64-i686-posix).
# Linux-only parts are left out or replaced by src/win/ (SPTI for SG_IO, CNG
# for the kernel's AES-XTS, the POSIX calls in compat.h).
set -euo pipefail
ARCH=${1:-x64}
case $ARCH in
    x64) CC=x86_64-w64-mingw32-gcc-posix ;;
    x86) CC=i686-w64-mingw32-gcc-posix ;;
    *) echo "x64 or x86"; exit 2 ;;
esac
cd "$(dirname "$0")/.."
VERSION=$(sed -n 's/^VERSION := //p' Makefile)
OUT=build/win-$ARCH
OBJ=$OUT/obj
mkdir -p "$OBJ"
CFLAGS="-std=gnu11 -O2 -Wall -Wextra -include src/win/compat.h -Isrc/win/include -Iinclude -Isrc/fs \
 -DUDF_VERSION=\"$VERSION\" -D_WIN32_WINNT=0x0601"
CORE="src/win/compat.c src/win/spti.c src/win/crypt_win.c $(ls src/core/*.c) src/io/dev.c src/io/bcache.c
 src/io/mmc.c src/crypt/argon2.c src/crypt/luks2.c src/crypt/sha256.c $(ls src/fs/*.c)"
warn=0
objs=""
for f in $CORE; do
    o=$OBJ/$(echo "$f" | tr / _ | sed 's/\.c$/.o/')
    if [ ! -e "$o" ] || [ "$f" -nt "$o" ] || [ -n "$(find include src/win -newer "$o" -name '*.h' | head -1)" ]; then
        $CC $CFLAGS -c "$f" -o "$o" 2> "$o.log" || { cat "$o.log"; exit 1; }
        [ -s "$o.log" ] && { cat "$o.log"; warn=1; }
    fi
    objs="$objs $o"
done
for t in mkudf26 udf-inspect udf-drive udf26top; do
    $CC $CFLAGS -static -o "$OUT/$t.exe" "tools/$t.c" $objs -lbcrypt 2> "$OBJ/$t.log" || { cat "$OBJ/$t.log"; exit 1; }
    [ -s "$OBJ/$t.log" ] && { cat "$OBJ/$t.log"; warn=1; }
done
# udf26fs on WinFsp: its headers (WINFSP_SDK: the "inc" of WinFsp's
# developer files); its DLL is loaded at run time from WinFsp's installation
# folder (FspLoad), not linked
WINFSP_SDK=${WINFSP_SDK:-investigacion/windows/winfsp-sdk}
if [ -d "$WINFSP_SDK/inc/winfsp" ]; then
    $CC $CFLAGS -isystem "$WINFSP_SDK/inc" -static -o "$OUT/udf26fs.exe" src/win/udf26fs_win.c src/fuse/mon.c $objs \
        -lbcrypt -ladvapi32 2> "$OBJ/udf26fs.log" || { cat "$OBJ/udf26fs.log"; exit 1; }
    [ -s "$OBJ/udf26fs.log" ] && { cat "$OBJ/udf26fs.log"; warn=1; }
else
    echo "(udf26fs.exe left out: no WinFsp developer files in $WINFSP_SDK)"
fi
ls -l "$OUT"/*.exe
[ $warn -eq 0 ] && echo "== Windows $ARCH $VERSION: built, no warnings" || echo "== Windows $ARCH $VERSION: built WITH WARNINGS"
