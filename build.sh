#!/bin/bash
# build.sh - Build, then prove the build is coherent.
#
#   ./build.sh            make all, then check
#   ./build.sh --clean    rebuild everything from scratch, then check
#   ./build.sh --check    only check, build nothing
#
# After make it checks that:
#   - every object has a dependency file (.d) and is newer than every source
#     and header listed in it (a stale object built against an old header
#     gives bugs that no source change fixes);
#   - every program is newer than every object it links;
#   - the compiler printed no warning.
# Exit 0 only if all of that holds. The output is meant to be read.

set -uo pipefail
ROOT="$(cd "$(dirname "$0")" && pwd)"
cd "$ROOT"
OBJ=build/obj BIN=build/bin
MODE=build
case "${1:-}" in
    --clean) MODE=clean ;;
    --check) MODE=check ;;
    "") ;;
    *) sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac

rc=0
fail() { echo "  FAIL  $*"; rc=1; }

if [ "$MODE" != check ]; then
    # (Linux 2.4 has no FUSE, and SuSE 8.0 no pkg-config to ask about it)
    case $(uname -r) in 2.4.*) NEED="gcc make" ;; *) NEED="gcc make pkg-config" ;; esac
    for c in $NEED; do command -v $c >/dev/null || { echo "missing: $c (apt-get install build-essential pkg-config)"; exit 1; }; done
    pkg-config --atleast-version=3.2 fuse3 2>/dev/null || pkg-config --atleast-version=2.5 fuse 2>/dev/null ||
        case $(pkg-config --modversion fuse 2>/dev/null) in
        2.[0-4]*) echo "libfuse $(pkg-config --modversion fuse) is older than udf26fs takes (2.5): only the tools; mount with the kernel module" ;;
        "") case $(uname -r) in
            2.4.*|2.6.[0-9]|2.6.[0-9][.-]*|2.6.1[0-3]*) echo "no libfuse (nor FUSE in this kernel): only the tools; mount with the kernel module" ;;
            *) echo "missing: libfuse 3.2 or later, or 2.5 (apt-get install libfuse3-dev, or libfuse-dev)"; exit 1 ;;
            esac ;;
        *) echo "missing: libfuse 3.2 or later, or 2.5 (apt-get install libfuse3-dev, or libfuse-dev)"; exit 1 ;;
        esac
    [ "$MODE" = clean ] && rm -rf "$OBJ" "$BIN"
    out=$(make -j"$(nproc)" all 2>&1); mrc=$?
    echo "$out" | grep -E "^  (CC|LD) " | sed 's/^/  /' | head -40
    n=$(echo "$out" | grep -cE "^  (CC|LD) ")
    echo "== make: exit $mrc, $n steps"
    warn=$(echo "$out" | grep -E "warning:|error:")
    if [ -n "$warn" ]; then echo "$warn" | head -30; fail "the compiler printed $(echo "$warn" | wc -l) warning/error line(s)"; fi
    [ $mrc -eq 0 ] || { fail "make failed"; echo "$out" | tail -20; exit 1; }
fi

# objects vs the sources/headers they were built from
nobj=0
while IFS= read -r o; do
    nobj=$((nobj + 1))
    d="${o%.o}.d"
    if [ ! -f "$d" ]; then fail "$o has no dependency file (built before -MMD; run ./build.sh --clean)"; continue; fi
    # prerequisites: everything after the first ':' of the first rule, joined lines
    deps=$(sed -e ':a' -e '/\\$/N; s/\\\n//; ta' "$d" | head -1 | cut -d: -f2-)
    for f in $deps; do
        if [ ! -e "$f" ]; then fail "$o was built from $f, which no longer exists"; continue; fi
        [ "$f" -nt "$o" ] && fail "$o is older than $f"
    done
done < <(find "$OBJ" -name '*.o' ! -path '*/legacy/*' 2>/dev/null | sort)

# programs vs their objects and (for tools) their dependency files
nbin=0
check_bin() {   # binary, dependency file or objects...
    local b="$1"; shift
    [ -x "$b" ] || { fail "$b was not built"; return; }
    nbin=$((nbin + 1))
    for f in "$@"; do [ -e "$f" ] && [ "$f" -nt "$b" ] && fail "$b is older than $f"; done
}
CORE=$(find "$OBJ/core" "$OBJ/io" -name '*.o' 2>/dev/null | grep -E '/core/|/io/(dev|bcache|mmc)\.o$')
[ ! -d "$OBJ/fuse" ] && case $(pkg-config --modversion fuse 2>/dev/null) in 2.[0-4]*|"") true ;; *) false ;; esac ||       # (the tools alone, see above)
    check_bin "$BIN/udf26fs" "$OBJ/fuse/udf26fs.o" $(find "$OBJ/fs" -name '*.o') $CORE
for t in tools/*.c; do
    n=$(basename "$t" .c)
    d="$OBJ/tools/$n.d"
    deps=""
    [ -f "$d" ] && deps=$(sed -e ':a' -e '/\\$/N; s/\\\n//; ta' "$d" | head -1 | cut -d: -f2-)
    [ -f "$d" ] || fail "$BIN/tools/$n has no dependency file (run ./build.sh --clean)"
    check_bin "$BIN/tools/$n" $deps $CORE
done

echo "== checked $nobj objects and $nbin programs: $([ $rc -eq 0 ] && echo 'build is coherent' || echo 'PROBLEMS above')"
exit $rc
