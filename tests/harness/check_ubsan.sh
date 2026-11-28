#!/usr/bin/env bash
# check_ubsan.sh - UndefinedBehaviorSanitizer run of the Spyro 1 attract
# demo in the clang-19 UBSan tree (build/linux-ubsan-clang: the
# linux-release configuration with every TU, the generated recomp modules,
# SDL and PsyCross built -fsanitize=undefined, configured with
# OPENPETE_UBSAN_STRICT=ON).
#
# OPENPETE_UBSAN_STRICT compiles the guest CPU stand-ins (each game's
# generated module, core/psx/cpu.c and the Spyro 1 render-decouple ALU
# hooks) with -fno-sanitize-recover=shift,signed-integer-overflow,
# float-cast-overflow,bounds: the first such report in them aborts the run.
# Every other TU recovers and logs. The run is the oracle replay of the
# attract-demo golden (tests/harness/check_psx_oracle.sh against the UBSan
# binary), so the guest code executes the demo's level loads and gameplay
# and the oracle verdict holds for the instrumented binary too.
#
# Engagement: the run must end with `openpete-exit: reason=psxtrace-eof`
# (the whole golden consumed), and the Spyro 1 module must reference a
# non-recoverable handler (__ubsan_handle_*_abort: the strict options
# reached the generated C; with every shift in it unsigned, the signed
# div/rem overflow checks are the ones left). A report in a strict TU fails the
# check whether or not the abort was reached.
#
# Reports go to OUT/ubsan.<pid>; reports from the other TUs are counted and
# listed by site, not failed on. The symbolizer runs through
# tests/harness/tsan/llvm-symbolizer for the reason given there.
#
# Usage:
#   tests/harness/check_ubsan.sh [--build-dir=DIR] [--out DIR]
#   tests/harness/check_ubsan.sh --build-only [--build-dir=DIR]
# --build-only configures DIR when it has no build.ninja and builds the
# openpete target under nice 10 with OPENPETE_UBSAN_JOBS jobs (default: the
# CPU count); a run never builds. OPENPETE_FRAME_LIMIT passes through to the
# oracle harness; a truncated run never reaches psxtrace-eof and fails.
# Exit 0 PASS. 1 FAIL: a strict-TU report, an abort, an oracle divergence,
# no psxtrace-eof, or a binary that is not strict-instrumented. 64 SKIP: no
# clang-19, no binary, no disc or no golden capture tooling.
set -u
set -o pipefail

# Unattended launcher: every run this script starts is silenced.
# (scripts/fences/rumble_guard.py enforces this.)
export OPENPETE_VIBRATION=0

cd "$(dirname "$0")/../.."
ROOT="$PWD"
# shellcheck source=scripts/lib/game.sh
source scripts/lib/game.sh

BUILD_DIR=build/linux-ubsan-clang
OUT=""
BUILD_ONLY=0
prev=""
for a in "$@"; do
    case "$a" in
        --build-dir=*) BUILD_DIR="${a#*=}";;
        --out=*)       OUT="${a#*=}";;
        --build-only)  BUILD_ONLY=1;;
    esac
    [[ "$prev" == --out ]] && OUT="$a"
    prev="$a"
done
TAG=ubsan
GAME=spyro-1

if [[ "$BUILD_ONLY" == 1 ]]; then
    for c in clang-19 clang++-19 ninja; do
        command -v "$c" >/dev/null 2>&1 || { echo "$TAG: SKIP (no $c)"; exit 64; }
    done
    F="-fsanitize=undefined -fsanitize-recover=all -fno-omit-frame-pointer -g"
    if [[ ! -f "$BUILD_DIR/build.ninja" ]]; then
        cmake -S . -B "$BUILD_DIR" -G Ninja \
            -DCMAKE_PROJECT_openpete_INCLUDE="$ROOT/cmake/presets/linux-release.cmake" \
            -DCMAKE_C_COMPILER=clang-19 -DCMAKE_CXX_COMPILER=clang++-19 \
            -DCMAKE_C_FLAGS="$F" -DCMAKE_CXX_FLAGS="$F -Wno-c++11-narrowing" \
            -DOPENPETE_UBSAN_STRICT=ON ||
            { echo "$TAG: FAIL (configure of $BUILD_DIR)"; exit 1; }
    fi
    grep -q '^OPENPETE_UBSAN_STRICT:[A-Z]*=ON$' "$BUILD_DIR/CMakeCache.txt" ||
        cmake "$BUILD_DIR" -DOPENPETE_UBSAN_STRICT=ON > /dev/null ||
        { echo "$TAG: FAIL (OPENPETE_UBSAN_STRICT on $BUILD_DIR)"; exit 1; }
    nice -n 10 cmake --build "$BUILD_DIR" -j"${OPENPETE_UBSAN_JOBS:-$(nproc)}" --target openpete ||
        { echo "$TAG: FAIL (build of $BUILD_DIR)"; exit 1; }
    echo "$TAG: built $BUILD_DIR/openpete"
    exit 0
fi

PG_BUILD_DIR="$BUILD_DIR"
pg_resolve "$GAME" || exit 64
[[ -x "$PG_BIN"  ]] || { echo "$TAG: SKIP (no binary at $PG_BIN; run --build-only)"; exit 64; }
[[ -f "$PG_DISC" ]] || { echo "$TAG: SKIP (no disc at $PG_DISC)"; exit 64; }
SYMB=llvm-symbolizer-19
command -v "$SYMB" >/dev/null 2>&1 || { echo "$TAG: SKIP (no $SYMB)"; exit 64; }
# An uninstrumented or non-strict build runs clean and reports nothing:
# refuse it. grep reads all of nm's output: an early exit would fail the
# pipeline.
nm --defined-only "$PG_BIN" 2>/dev/null | grep ' __ubsan_handle_type_mismatch_v1$' >/dev/null ||
    { echo "$TAG: FAIL ($PG_BIN is not built with -fsanitize=undefined)"; exit 1; }
MODULE="$(dirname "$PG_BIN")/spyro1-recomp.so"
[[ -f "$MODULE" ]] || { echo "$TAG: FAIL (no module at $MODULE)"; exit 1; }
nm -D --undefined-only "$MODULE" 2>/dev/null | grep -E ' __ubsan_handle_[a-z0-9_]+_abort$' >/dev/null ||
    { echo "$TAG: FAIL ($MODULE calls no non-recoverable handler: OPENPETE_UBSAN_STRICT is off)"; exit 1; }

[[ -n "$OUT" ]] || OUT="$OPENPETE_SANDBOX/$TAG"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
LOG="$OUT/console.log"
ORACLE="$OUT/oracle.out"
rm -f "$LOG" "$ORACLE" "$OUT"/ubsan.* "$OUT/symbolizer.err"

OPENPETE_BIN="$PG_BIN" OPENPETE_ORACLE_LOG="$LOG" \
    OPENPETE_TSAN_SYMBOLIZER=$SYMB OPENPETE_TSAN_SYMBOLIZER_LOG="$OUT/symbolizer.err" \
    UBSAN_OPTIONS="print_stacktrace=1:report_error_type=1:halt_on_error=0:log_path=$OUT/ubsan:external_symbolizer_path=$ROOT/tests/harness/tsan/llvm-symbolizer" \
    tests/harness/check_psx_oracle.sh --game "$GAME" > "$ORACLE" 2>&1
rc=$?
[[ "$rc" == 64 ]] && { echo "$TAG: SKIP (oracle harness skipped; see $ORACLE)"; exit 64; }
grep -E '^\[psx-oracle\] verdict|verdict:' "$ORACLE" | tail -1
[[ -f "$LOG" ]] || { echo "$TAG: FAIL (no console log at $LOG)"; exit 1; }

# A strict TU is a generated module source, core/psx/cpu.c or
# render_decouple.c; the site is the first `path:line:col: runtime error`.
shopt -s nullglob
strict=0
other=0
for f in "$OUT"/ubsan.*; do
    while IFS= read -r site; do
        case "$site" in
            */generated/*|*/core/psx/cpu.c:*|*/renderer/render_decouple.c:*)
                strict=$((strict + 1)); echo "$TAG: strict report: $site";;
            *) other=$((other + 1));;
        esac
    done < <(sed -n 's/^\([^ ]*:[0-9]*:[0-9]*\): runtime error: .*/\1/p' "$f")
done
shopt -u nullglob
echo "$TAG: $strict strict-TU report(s), $other other report(s) in $OUT/ubsan.*"
(( strict == 0 )) || { echo "$TAG: FAIL ($strict report(s) in a strict TU)"; exit 1; }
grep -q 'openpete-exit: reason=psxtrace-eof' "$LOG" ||
    { echo "$TAG: FAIL (no psxtrace-eof: the run stopped before the golden's end; see $LOG)"; exit 1; }
[[ "$rc" == 0 ]] || { echo "$TAG: FAIL (oracle harness exit $rc; see $ORACLE)"; exit 1; }
echo "$TAG: PASS ($GAME attract demo to psxtrace-eof, 0 strict-TU reports)"
exit 0
