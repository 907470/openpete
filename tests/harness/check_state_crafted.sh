#!/usr/bin/env bash
# check_state_crafted.sh - savestate files with a malformed field are
# refused whole at load (Spyro 2).
#
# A run of games/spyro-2/bk2/shady-oasis-flame.bk2 saves a state at feed key
# 1500; the harness writes crafted copies of it, and a fresh process asks to
# load each at 1560:
#
#   control   the state unchanged: the log shows it loaded (the load path
#             the crafted legs take engages)
#   cd-0      the CD section's sector size 0 (PsyCross divides by it)
#   cd-2000   the CD section's sector size 2000 (no CD image format)
#   pend-idx  the game-extra section's pending-write trailer holding one
#             entry that covers an empty record at save index 0x01000000
#   pend-wrap the trailer holding entries of length 8 then 0xFFFFFFF8,
#             whose running sum wraps 32 bits
#   card-path the card section's slot 1 path filled to its last byte with
#             no NUL
#
# A crafted leg passes when the run exits 0, the log names the refusal,
# shows no load, and its gameplay hash log is byte-identical to the clean
# run's (nothing was restored).
#
# Usage: tests/harness/check_state_crafted.sh
# Exit 0 PASS, 1 FAIL, 64 SKIP (no binary or disc). Runs from anywhere.
set -u
set -o pipefail

cd "$(dirname "$0")/../.."
# shellcheck source=scripts/lib/game.sh
source scripts/lib/game.sh
pg_resolve spyro-2 || exit 64
# shellcheck source=scripts/lib/build_lock.sh
source scripts/lib/build_lock.sh
op_build_read_lock "$PG_BIN" state-crafted || exit 75
if [ ! -x "$PG_BIN" ]; then echo "SKIP: no binary at $PG_BIN"; exit 64; fi
if [ ! -f "$PG_DISC" ]; then echo "SKIP: no disc at $PG_DISC"; exit 64; fi

OUT="${TMPDIR:-/tmp}/openpete-state-crafted.$$"
mkdir -p "$OUT"
trap 'rm -rf "${OUT:?}"' EXIT

MOVIE=games/spyro-2/bk2/shady-oasis-flame.bk2
KEY=1500
LKEY=1560

run() { # $1 csv  $2 extra-args...
    local csv="$1"; shift
    local PG_CAPTURE_TIMEOUT=600
    pg_capture "$csv.log" "$csv" -- \
        --bk2 "$MOVIE" --bk2-stop-on-end --no-card --frame-limit 3000 \
        --unlock-frames 0-3000 --gameplay-hash-log "$csv" "$@"
}

fail=0
run "$OUT/clean.csv" || { echo "clean run FAILED"; exit 1; }
rm -f "${OUT:?}/base.state"
run "$OUT/save.csv" --state-save-on-frame "$KEY" --state-save-output "$OUT/base.state" ||
    { echo "save run FAILED"; exit 1; }
[ -f "$OUT/base.state" ] || { echo "save run wrote no state FAIL"; exit 1; }

# Write the crafted copies; each leg's name is the file's stem.
python3 - "$OUT" <<'EOF' || { echo "crafting FAILED"; exit 1; }
import struct, sys
out = sys.argv[1]
b = bytearray(open(f"{out}/base.state", "rb").read())
magic, version = struct.unpack_from("<II", b, 0)
assert magic == 0x3176534F and version >= 7, (hex(magic), version)
HDR = 124
# u32 fields after magic, version and the 32-byte ident.
(frame, cpu, ram, scratch, vram, vbl, spu, spumem, cd, extra, tag, arena) = struct.unpack_from("<12I", b, 40)
registry = struct.unpack_from("<I", b, 120)[0]
cd_at = HDR + cpu + ram + scratch + vram + spu + spumem
card = len(b) - HDR - (cpu + ram + scratch + vram + spu + spumem + cd + extra + arena + tag + registry)
extra_at = cd_at + cd + card
assert struct.unpack_from("<i", b, cd_at + 4)[0] in (2048, 2352)
assert struct.unpack_from("<II", b, extra_at + extra - 8) == (0, 0x31504D4D), "no empty pending trailer"

def write(name, data):
    open(f"{out}/{name}.state", "wb").write(data)

for name, size in (("cd-0", 0), ("cd-2000", 2000)):
    c = bytearray(b)
    struct.pack_into("<i", c, cd_at + 4, size)
    write(name, c)

def with_pend(entries):
    c = bytearray(b)
    at = extra_at + extra - 8
    c[at:at + 8] = entries + struct.pack("<II", len(entries), 0x31504D4D)
    struct.pack_into("<I", c, 40 + 9 * 4, extra + len(entries))
    return c

c = bytearray(b)
CARD_PATH = 1280
c[cd_at + cd + 4:cd_at + cd + 4 + CARD_PATH] = b"A" * CARD_PATH
write("card-path", c)
write("pend-idx", with_pend(struct.pack("<9I", 36, 0, 0, 0, 0x100, 0, 1, 0x01000000, 1)))
write("pend-wrap", with_pend(struct.pack("<4I", 8, 1, 0xFFFFFFF8, 0)))
EOF

# The unchanged state loads: the crafted legs below exercise this path.
run "$OUT/control.csv" --state-load-on-frame "$LKEY" --state-load-input "$OUT/base.state" ||
    { echo "control run FAILED"; fail=1; }
if grep -q "loaded $OUT/base.state" "$OUT/control.csv.log"; then
    echo "control: loaded PASS"
else
    echo "control: the unchanged state did not load VACUOUS FAIL"; fail=1
fi

for leg in cd-0 cd-2000 pend-idx pend-wrap card-path; do
    st="$OUT/$leg.state"
    run "$OUT/$leg.csv" --state-load-on-frame "$LKEY" --state-load-input "$st"
    rc=$?
    case "$leg" in
        cd-*)   why="sector size" ;;
        pend-*) why="pending save write" ;;
        card-*) why="not terminated" ;;
    esac
    n=$(grep -c "$st: .*$why.*load refused\|$st: load refused" "$OUT/$leg.csv.log")
    if [ $rc -ne 0 ]; then
        echo "$leg: run exited $rc FAIL"; fail=1
    elif grep -q "loaded $st" "$OUT/$leg.csv.log"; then
        echo "$leg: the crafted state loaded FAIL"; fail=1
    elif ! grep -q "$st: .*$why" "$OUT/$leg.csv.log" || [ "$n" -eq 0 ]; then
        echo "$leg: no refusal naming the $why logged FAIL"; fail=1
    elif ! cmp -s "$OUT/clean.csv" "$OUT/$leg.csv"; then
        echo "$leg: refused but DIVERGED from clean FAIL"; fail=1
    else
        echo "$leg: $(grep -o "$st: .*$why[^;]*" "$OUT/$leg.csv.log" | head -1 | sed "s|$st|state|"); byte-identical to clean PASS"
    fi
done
[ $fail = 0 ] && echo "check_state_crafted: ALL PASS" || echo "check_state_crafted: FAIL"
exit $fail
