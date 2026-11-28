#!/usr/bin/env bash
# check_config_env_store.sh - the OPENPETE_* values a launcher-path boot
# runs with, from an openpete.toml [env] table, a game scope's [env] table,
# a flag and the real environment (Spyro 1).
#
# The identified config stage publishes its [env] winners, and the option
# parser the variables --freecam-pose, --freecam-path and --player-pose
# stand for, in the variable store (core/host/env_rows.c) rather than the
# process environment, since the launcher's window, device and threads may
# exist by then. A bug bundle's env.txt lists every set OPENPETE_* variable
# as the program reads it (the store, else the environment), so it holds the
# values the live registry rows and every other reader see.
#
# Runs, each headless in its own sandbox root: an --ingest of the disc into
# the sandbox's library, then a boot with no --disc, which takes the
# launcher's library path to the game, with --config naming a file that
# sets OPENPETE_PHASE_TIMERS in [env], OPENPETE_TERRAIN_NOTEX in
# [game.spyro-1.env] and OPENPETE_TERRAIN_FLAT in [env] while the real
# environment sets OPENPETE_TERRAIN_FLAT=0, and --freecam-pose. Each value
# is a live registry row's default, so the run draws what a run without
# them draws. OPENPETE_BUGREPORT_AT writes a bundle at VBL PRESS.
#
# Instrument: the bundle's env.txt. Pass criterion: env.txt holds
# OPENPETE_PHASE_TIMERS=0, OPENPETE_TERRAIN_NOTEX=0, OPENPETE_TERRAIN_FLAT=0
# (the real environment beats the file's 1) and OPENPETE_FREECAM_POSE=<the
# flag's pose>, and the boot log names the library lock. With
# --ref-bin=BIN, the same two runs of BIN (a build from before the store)
# give an env.txt whose sorted lines, OPENPETE_SANDBOX and
# OPENPETE_CARD_DIR removed (the run roots differ), equal this build's.
#
# Verdict line:
#   [config-env-store] vars=<n> ref=<same|differs|none> verdict=PASS|FAIL
#
# Usage: tests/harness/check_config_env_store.sh [--build-dir=DIR] [--ref-bin=BIN]
# Exit 0 PASS, 1 FAIL, 64 SKIP (binary or disc missing).
# xvfb-guard: no-launch (every run is headless)
set -u
cd "$(dirname "$0")/../.."
# shellcheck source=scripts/lib/sandbox.sh
source scripts/lib/sandbox.sh
# shellcheck source=scripts/lib/own_children.sh
source scripts/lib/own_children.sh

BUILD_DIR=build/linux-release
REF_BIN=""
for a in "$@"; do
    case "$a" in
        --build-dir=*) BUILD_DIR="${a#--build-dir=}";;
        --ref-bin=*) REF_BIN="${a#--ref-bin=}";;
    esac
done
BIN="$BUILD_DIR/openpete"
DISC="games/spyro-1/spyro-1/build/SCUS-94228.cue"
[[ -x "$BIN" && -f "$DISC" ]] || { echo "config-env-store: SKIP (binary or disc missing)"; exit 64; }
[[ -z "$REF_BIN" || -x "$REF_BIN" ]] || { echo "config-env-store: --ref-bin $REF_BIN is not executable"; exit 1; }

OUT="$BUILD_DIR/config-env-store"
rm -rf "${OUT:?}"
mkdir -p "$OUT"
ABS_OUT="$(cd "$OUT" && pwd)"
ABS_DISC="$(cd "$(dirname "$DISC")" && pwd)/$(basename "$DISC")"
PRESS=600
POSE="pos=(84992, 45582, 9948) yaw=1024 pitch=160"
TOML="$ABS_OUT/openpete.toml"
cat >"$TOML" <<'EOF'
[env]
OPENPETE_PHASE_TIMERS = "0"
OPENPETE_TERRAIN_FLAT = "1"
[game.spyro-1.env]
OPENPETE_TERRAIN_NOTEX = "0"
EOF

fail=()

# boot TAG BIN: ingest the disc into a fresh sandbox's library, boot from
# the library with the config and the flag, and extract the bundle's env.txt
# to $OUT/env-TAG.txt.
boot() {
    local tag="$1" bin="$2" root
    root="$(op_sandbox_run_root)" || { fail+=("$tag: no sandbox root"); return; }
    local -a pre=(env OPENPETE_VIBRATION=0 "OPENPETE_SANDBOX=$root" "OPENPETE_CARD_DIR=$root/cards")
    rm -f "$OUT/ingest-$tag.log" "$OUT/boot-$tag.log" "$OUT/env-$tag.txt"
    op_own_run timeout -k 10 600 "${pre[@]}" "$bin" --headless --mute 1 --no-card \
        --ingest "$ABS_DISC" --frame-limit 1 </dev/null >"$OUT/ingest-$tag.log" 2>&1 ||
        { fail+=("$tag: the ingest failed (see $OUT/ingest-$tag.log)"); return; }
    op_own_run timeout -k 10 600 "${pre[@]}" OPENPETE_TERRAIN_FLAT=0 "OPENPETE_BUGREPORT_AT=$PRESS" \
        OPENPETE_BUGREPORT_NOTE=0 "$bin" --headless --mute 1 --no-card --config "$TOML" \
        --freecam-pose "$POSE" --frame-limit $((PRESS + 60)) </dev/null >"$OUT/boot-$tag.log" 2>&1 ||
        fail+=("$tag: the boot failed (see $OUT/boot-$tag.log)")
    grep -q "library: library lock taken" "$OUT/boot-$tag.log" ||
        fail+=("$tag: the boot took no library lock; the launcher's library path did not run")
    local zip
    zip="$(find "$root" -name 'bug-*.zip' | head -n 1)"
    if [[ -z "$zip" ]]; then
        fail+=("$tag: the boot wrote no bundle (see $OUT/boot-$tag.log)")
        return
    fi
    python3 -I - "$zip" "$OUT/env-$tag.txt" <<'PY'
import sys, zipfile
lines = zipfile.ZipFile(sys.argv[1]).read("env.txt").decode().splitlines()
keep = sorted(l for l in lines if l and not l.startswith(("OPENPETE_SANDBOX=", "OPENPETE_CARD_DIR=")))
open(sys.argv[2], "w").write("".join(l + "\n" for l in keep))
PY
    [[ -s "$OUT/env-$tag.txt" ]] || fail+=("$tag: env.txt is empty")
}

boot new "$BIN"
for want in "OPENPETE_PHASE_TIMERS=0" "OPENPETE_TERRAIN_NOTEX=0" "OPENPETE_TERRAIN_FLAT=0" \
            "OPENPETE_FREECAM_POSE=$POSE"; do
    grep -qxF -- "$want" "$OUT/env-new.txt" 2>/dev/null || fail+=("new: env.txt lacks '$want'")
done
vars="$(wc -l <"$OUT/env-new.txt" 2>/dev/null || echo 0)"

ref=none
if [[ -n "$REF_BIN" ]]; then
    boot ref "$REF_BIN"
    if cmp -s "$OUT/env-new.txt" "$OUT/env-ref.txt"; then
        ref=same
    else
        ref=differs
        fail+=("ref: env.txt differs from the reference build's (diff $OUT/env-ref.txt $OUT/env-new.txt)")
    fi
fi

for f in "${fail[@]}"; do echo "config-env-store: $f"; done
verdict=PASS
[[ ${#fail[@]} -eq 0 ]] || verdict=FAIL
echo "[config-env-store] vars=$vars ref=$ref verdict=$verdict"
[[ "$verdict" == PASS ]]
