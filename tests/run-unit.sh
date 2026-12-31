#!/bin/bash
# run-unit.sh - Build and run the engine unit tests on the host, three ways:
#   plain   -O2, the real timing behaviour
#   asan    AddressSanitizer + UndefinedBehaviorSanitizer (memory errors, leaks, UB)
#   tsan    ThreadSanitizer (data races between FUSE threads and the writer thread)
# then cross-checks the volume layer against udfinfo (tests/run-crosscheck.sh)
# and tests the formatter (tests/run-mkfs.sh).
#
# These tests only touch image files under build/test-work; nothing is mounted,
# so they are safe to run on the host.
#
# Usage: tests/run-unit.sh [--only STAGE[,STAGE...]] [variant...] [-- test-name...]
#        stages: test_bcache test_space test_fs test_check test_kcore test_kwrite test_kvat crosscheck mkfs (default: all)
#        variants: plain asan tsan (default: all three; crosscheck and mkfs always use ASan)
#        (test names select tests in every suite; a suite with no match runs nothing)
#        With no argument it runs every suite in every variant.
# Log:   tests/results/unit-<timestamp>.log (summary at the end)

set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
OUT=build/tests
WORK=build/test-work
LOG="tests/results/unit-$(date +%Y%m%d-%H%M%S).log"
mkdir -p "$OUT" "$WORK" tests/results

VARIANTS=(); TESTS=(); ONLY=""
while [ $# -gt 0 ]; do
    if [ "$1" = "--only" ]; then ONLY=",$2,"; shift 2; continue; fi
    if [ "$1" = "--" ]; then shift; TESTS=("$@"); break; fi
    VARIANTS+=("$1"); shift
done
[ ${#VARIANTS[@]} -eq 0 ] && VARIANTS=(plain asan tsan)

# Each suite: name and sources (all of them run in every variant)
declare -A SUITES=(
    [test_bcache]="tests/unit/test_bcache.c src/io/dev.c src/crypt/sha256.c src/crypt/argon2.c src/crypt/luks2.c src/crypt/xts_linux.c src/crypt/xts_soft.c src/io/mmc.c src/io/bcache.c"
    [test_space]="tests/unit/test_space.c src/core/vol.c src/core/space.c src/core/zones.c src/core/mkfs.c src/core/ondisk.c src/io/dev.c src/crypt/sha256.c src/crypt/argon2.c src/crypt/luks2.c src/crypt/xts_linux.c src/crypt/xts_soft.c src/io/mmc.c src/io/bcache.c"
)
SUITES[test_fs]="tests/unit/test_fs.c src/fs/inode.c src/fs/dir.c src/fs/file.c src/fs/fs.c src/fs/relocate.c src/core/vol.c src/core/space.c src/core/zones.c src/core/mkfs.c src/core/ondisk.c src/io/dev.c src/crypt/sha256.c src/crypt/argon2.c src/crypt/luks2.c src/crypt/xts_linux.c src/crypt/xts_soft.c src/io/mmc.c src/io/bcache.c"
SUITES[test_check]="${SUITES[test_fs]/test_fs.c/test_check.c} src/fs/check.c"
SUITES[test_crypt]="tests/unit/test_crypt.c src/crypt/sha256.c src/crypt/argon2.c src/crypt/luks2.c src/crypt/xts_linux.c src/crypt/xts_soft.c"
SUITES[test_kcore]="-Itests/unit/kcore -Ikernel/core tests/unit/test_kcore.c kernel/core/udf26_core.c src/core/ondisk.c"
SUITES[test_kwrite]="-Itests/unit/kcore -Ikernel/core tests/unit/test_kwrite.c kernel/core/udf26_core.c src/fs/inode.c src/fs/dir.c src/fs/file.c src/fs/fs.c src/fs/relocate.c src/core/vol.c src/core/space.c src/core/zones.c src/core/mkfs.c src/core/ondisk.c src/io/dev.c src/crypt/sha256.c src/crypt/argon2.c src/crypt/luks2.c src/crypt/xts_linux.c src/crypt/xts_soft.c src/io/mmc.c src/io/bcache.c"
SUITES[test_kvat]="${SUITES[test_kwrite]/test_kwrite.c/test_kvat.c}"
SUITE_ORDER=(test_crypt test_bcache test_space test_fs test_check test_kcore test_kwrite test_kvat)
stage() { [ -z "$ONLY" ] || [[ "$ONLY" == *",$1,"* ]]; }
BASE="-std=c11 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Wall -Wextra -Werror -Iinclude -pthread"

declare -A FLAGS=(
    [plain]="-O2 -g"
    [asan]="-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined -fno-sanitize-recover=all"
    [tsan]="-O1 -g -fsanitize=thread"
)

{
    echo "== unit tests $(date -Is) on $(hostname), commit $(git rev-parse --short HEAD)$(git diff --quiet || echo '+dirty') =="
    echo "   $(gcc --version | head -1)"
} | tee "$LOG"

declare -A RESULT
rc=0
any_suite=0
for s_ in "${SUITE_ORDER[@]}"; do stage "$s_" && any_suite=1; done
[ $any_suite -eq 1 ] || VARIANTS=()
for v in "${VARIANTS[@]}"; do
    RESULT[$v]="PASS"
    for suite in "${SUITE_ORDER[@]}"; do
        stage "$suite" || continue
        bin="$OUT/$suite-$v"
        echo "-- [$v] build $suite" | tee -a "$LOG"
        # shellcheck disable=SC2086
        gcc $BASE ${FLAGS[$v]} ${SUITES[$suite]} -o "$bin" >"$OUT/build-$suite-$v.txt" 2>&1
        b=$?
        tee -a "$LOG" <"$OUT/build-$suite-$v.txt"
        [ "$b" -ne 0 ] && { RESULT[$v]="BUILD FAILED ($suite)"; rc=1; continue; }
        echo "-- [$v] run $suite" | tee -a "$LOG"
        TSAN_OPTIONS="halt_on_error=1 second_deadlock_stack=1" \
        ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
            timeout 900 "$bin" "$WORK" "${TESTS[@]}" 2>&1 | tee -a "$LOG"
        r=${PIPESTATUS[0]}
        if [ "$r" -ne 0 ]; then RESULT[$v]="FAIL ($suite, exit $r)"; rc=1; fi
    done
done

# Volume layer: cross-check against udfinfo (built with ASan + UBSan); the
# formatter stage needs this udf-inspect too
if stage crosscheck || stage mkfs; then
echo "-- [crosscheck] build udf-inspect" | tee -a "$LOG"
gcc $BASE ${FLAGS[asan]} tools/udf-inspect.c src/core/vol.c src/core/space.c src/core/zones.c src/core/ondisk.c src/io/dev.c src/crypt/sha256.c src/crypt/argon2.c src/crypt/luks2.c src/crypt/xts_linux.c src/crypt/xts_soft.c src/io/mmc.c src/io/bcache.c \
    -o build/udf-inspect >"$OUT/build-inspect.txt" 2>&1
b=$?
tee -a "$LOG" <"$OUT/build-inspect.txt"
if stage crosscheck; then VARIANTS+=(crosscheck); fi
if [ "$b" -ne 0 ]; then
    RESULT[crosscheck]="BUILD FAILED"; rc=1
elif stage crosscheck; then
    ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" tests/run-crosscheck.sh build/udf-inspect 2>&1 | tee -a "$LOG"
    if [ "${PIPESTATUS[0]}" -eq 0 ]; then RESULT[crosscheck]="PASS"; else RESULT[crosscheck]="FAIL"; rc=1; fi
fi
fi

# Formatter: mkudf26 images checked with udfinfo and our volume layer (ASan + UBSan)
if stage mkfs; then
echo "-- [mkfs] build mkudf26" | tee -a "$LOG"
gcc $BASE ${FLAGS[asan]} tools/mkudf26.c src/core/mkfs.c src/core/ondisk.c src/core/surface.c src/core/vol.c src/core/space.c src/core/zones.c src/io/dev.c src/crypt/sha256.c src/crypt/argon2.c src/crypt/luks2.c src/crypt/xts_linux.c src/crypt/xts_soft.c src/io/mmc.c src/io/bcache.c \
    -o build/mkudf26 >"$OUT/build-mkudf26.txt" 2>&1
b=$?
tee -a "$LOG" <"$OUT/build-mkudf26.txt"
VARIANTS+=(mkfs)
if [ "$b" -ne 0 ] || [ "${RESULT[crosscheck]:-}" = "BUILD FAILED" ]; then
    RESULT[mkfs]="BUILD FAILED"; rc=1
else
    ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" tests/run-mkfs.sh build/mkudf26 build/udf-inspect 2>&1 | tee -a "$LOG"
    if [ "${PIPESTATUS[0]}" -eq 0 ]; then RESULT[mkfs]="PASS"; else RESULT[mkfs]="FAIL"; rc=1; fi
fi
fi

{
    echo "== summary =="
    for v in "${VARIANTS[@]}"; do printf '   %-6s %s\n' "$v" "${RESULT[$v]}"; done
    echo "   log: $LOG"
} | tee -a "$LOG"
exit $rc
