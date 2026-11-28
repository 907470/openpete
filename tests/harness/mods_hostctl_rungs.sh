# shellcheck shell=bash
# mods_hostctl_rungs.sh - the hostctl section of check_mods.sh: the api 13
# host-control entries, driven by the hostctl-probe fixture.
# SOURCED by tests/harness/check_mods.sh (helpers say/ok/bad, run_game, $WORK,
# $MODS_SRC); Spyro 1 only.
#
# Legs, each its own process:
#   fx       a copy declaring runahead = "host-fx": every writable
#            presentation and pace row is written to a distinct value
#            (alternately from the tick hook and the host hook), read back
#            three ticks later and restored; every gameplay write from its
#            tick hook returns -1 (V10); the host hook pauses-steps-resumes
#            and is refused bus calls, guest access and gameplay writes.
#   gameplay the manifest as written (no posture): every writable gameplay
#            value row the same way from the tick hook; a second gameplay
#            firing in one tick is refused; freecam_pose_set engages and
#            places the free camera; a counted rewind_hold seeks back.
#   runahead the fx copy under --runahead 1: gameplay writes stay -1 on
#            speculative and committed ticks alike.
#   noposture a mod without a posture under --runahead 1: runahead is
#            forced off.
#   restore  the fx copy holds fov 90 and is disabled by the toggle
#            schedule: the engine restores fov; re-enabled, it reads it.
#   menu     the fx leg's walk with the settings menu open from boot.
#   holds    two copies (mode 4, ids hostctl-probe and hostctl-probe-b)
#            hold and release turbo in turn: one copy's release leaves the
#            other's hold; both hold rewind_hold in one tick (20, then
#            5) and the timeline moves back by the larger; rewind_hold's range
#            is the --rewind 5 window's 149 ticks and a write past it is
#            refused; disabling the first copy releases its turbo hold
#            and leaves the second's.

HC_KEEP="${HC_KEEP:-}"
HC_FRAMES="${HC_FRAMES:-2400}"

# hc_mods <dir> <posture|-> [config line]... - copy the probe into <dir>,
# with `runahead = "<posture>"` added unless "-", and its config.toml.
hc_mods() {
    local dir="$1" posture="$2"; shift 2
    rm -rf "${dir:?}"
    mkdir -p "$dir"
    cp -r "$MODS_SRC/hostctl-probe" "$dir/hostctl-probe"
    rm -rf "${dir:?}/hostctl-probe/.build" "${dir:?}/hostctl-probe/data"
    [ "$posture" = "-" ] || sed -i "/^state   = \"none\"/a runahead = \"$posture\"" "$dir/hostctl-probe/mod.toml"
    printf '%s\n' "$@" > "$dir/hostctl-probe/config.toml"
    echo hostctl-probe > "$dir/enabled.txt"
}

# hc_sum <log> <field> - a field of the probe's summary line.
hc_sum() { grep -o "hostctl-probe: summary .*" "$1" | tail -1 | grep -o "$2=[0-9]*" | cut -d= -f2; }

# hc_keep <log> - copy a leg's log to $HC_KEEP when set.
hc_keep() { [ -z "$HC_KEEP" ] || cp "$1" "$HC_KEEP/"; }

# hc_walk <label> <log> - the walk changed rows, none failed, and the summary exists.
hc_walk() {
    local label="$1" log="$2" changed failed
    changed="$(hc_sum "$log" changed)"; failed="$(hc_sum "$log" failed)"
    if [ -z "$changed" ]; then bad "$label: no summary line (see $log)"; return; fi
    if [ "$changed" -gt 0 ] && [ "${failed:-1}" = 0 ]; then
        ok "$label: $changed rows read back changed, 0 failed ($(hc_sum "$log" skipped) skipped)"
    else
        bad "$label: changed=$changed failed=$failed: $(grep -o 'hc-rb [^ ]* FAIL.*' "$log" | head -5 | paste -sd'|' -)"
    fi
}

say "hostctl: fx leg (host-fx posture, presentation and pace rows)"
D="$WORK/hc-fx"
hc_mods "$D" host-fx "mode = 1" "start = 60" "pause_at = 40"
L="$(mktemp "$WORK/hc-fx.XXXXXX.log")"
run_game "$D" "$HC_FRAMES" > "$L" 2>&1
hc_keep "$L"
hc_walk "fx" "$L"
gpr="$(hc_sum "$L" gp_refused)"; gpa="$(hc_sum "$L" gp_accepted)"
if [ "${gpr:-0}" -gt 0 ] && [ "${gpa:-1}" = 0 ]; then ok "fx: gameplay write from the tick hook -1 on all $gpr ticks (V10)"
else bad "fx: gameplay writes refused=$gpr accepted=$gpa (want >0, 0)"; fi
pset="$(grep -o 'hc: pause set tick=[0-9]*' "$L" | grep -o '[0-9]*$')"
pseen="$(grep -o 'hc: paused seen tick=[0-9]*' "$L" | grep -o '[0-9]*$')"
if [ -n "$pset" ] && [ "$pset" = "$pseen" ]; then
    ok "fx: pause written in tick $pset applied before tick $((pset + 1))"
else bad "fx: pause set at '${pset:-none}', first seen paused at '${pseen:-none}'"; fi
if grep -q "hc: resumed tick=$((pset + 3)) steps=3" "$L"; then
    ok "fx: three frame_step firings from the host hook advanced three ticks, then resumed"
else bad "fx: step/resume line: $(grep -o 'hc: resumed.*' "$L" || echo none)"; fi
if grep -q "hc: host hook bus_call rc=-1 guest=NULL gameplay set rc=-1" "$L" &&
   grep -q "bus calls are refused in a host hook" "$L"; then
    ok "fx: host hook refused bus_call, guest access and a gameplay write"
else bad "fx: host hook refusals: $(grep -o 'hc: host hook.*' "$L" || echo none)"; fi

say "hostctl: gameplay leg (no posture, gameplay rows)"
D="$WORK/hc-gp"
hc_mods "$D" - "mode = 2" "start = 60" "rewind_ticks = 20"
L="$(mktemp "$WORK/hc-gp.XXXXXX.log")"
RUN_TIMEOUT=900 run_game "$D" 4400 --skip-to-level 10 --rewind 5 > "$L" 2>&1
hc_keep "$L"
hc_walk "gameplay" "$L"
if grep -q "hc: teleport fire twice in one tick rc=0,-1" "$L"; then ok "gameplay: second firing in one tick refused"
else bad "gameplay: $(grep -o 'hc: teleport.*' "$L" || echo 'no teleport line')"; fi
if grep -q "hc: freecam_pose_get rc=0 pos=(30000, 40000, 6000) yaw=1024" "$L"; then
    ok "gameplay: freecam_pose_set engaged and placed the free camera"
else bad "gameplay: freecam: $(grep -o 'hc: freecam.*' "$L" | paste -sd'|' -)"; fi

moved="$(grep -o 'rewind: seeks that moved: [0-9]*' "$L" | grep -o '[0-9]*$')"
if grep -q "hc: rewind_hold 20 rc=0" "$L" && [ "${moved:-0}" = 20 ]; then
    ok "gameplay: rewind_hold 20 moved the timeline back 20 seeks"
else bad "gameplay: rewind_hold: $(grep -o 'hc: rewind_hold.*' "$L" || echo 'not written'), seeks moved ${moved:-none}"; fi

say "hostctl: runahead leg (host-fx posture under --runahead 1)"
D="$WORK/hc-ra"
hc_mods "$D" host-fx "mode = 1" "start = 60"
L="$(mktemp "$WORK/hc-ra.XXXXXX.log")"
OPENPETE_RA_PREDICT_CHECK=1 RUN_TIMEOUT=900 run_game "$D" 3000 --runahead 1 --skip-to-level 10 > "$L" 2>&1
hc_keep "$L"
gpr="$(hc_sum "$L" gp_refused)"; gpa="$(hc_sum "$L" gp_accepted)"
chk="$(grep -oE '\[ra-predict\] checked=[0-9]+' "$L" | tail -1 | grep -o '[0-9]*$')"
if [ "${chk:-0}" -gt 0 ] && [ "${gpr:-0}" -gt 0 ] && [ "${gpa:-1}" = 0 ]; then
    ok "runahead: $chk speculations checked; gameplay write -1 on all $gpr tick-hook calls"
else bad "runahead: speculations checked=${chk:-none} refused=$gpr accepted=$gpa (see $L)"; fi

say "hostctl: noposture leg (a mod with no runahead posture under --runahead 1)"
D="$WORK/hc-np"
hc_mods "$D" - "mode = 2" "start = 100000"
L="$(mktemp "$WORK/hc-np.XXXXXX.log")"
run_game "$D" 600 --runahead 1 > "$L" 2>&1
hc_keep "$L"
if grep -q 'disabled: mod "hostctl-probe" declares no runahead' "$L" && ! grep -q "runahead: armed" "$L"; then
    ok "noposture: runahead forced off while the posture-less mod is enabled"
else bad "noposture: $(grep -o 'runahead: .*' "$L" | head -3 | paste -sd'|' -)"; fi

say "hostctl: restore leg (disable restores the mod's write)"
D="$WORK/hc-rs"
hc_mods "$D" host-fx "mode = 1" "start = 100000" "hold_at = 200"
L="$(mktemp "$WORK/hc-rs.XXXXXX.log")"
OPENPETE_MODS_TOGGLE="400:hostctl-probe:0,600:hostctl-probe:1" run_game "$D" 1600 > "$L" 2>&1
hc_keep "$L"
before="$(grep -o 'hc: fov hold 90 tick=[0-9]* rc=0 before=[-0-9.e+]*' "$L" | grep -o 'before=.*' | cut -d= -f2)"
if [ -n "$before" ] && grep -q "host control fov restored for disabled mod hostctl-probe (rc 0)" "$L" &&
   grep -q "hc: toggle on=1 fov=$before\$" "$L"; then
    ok "restore: fov written by the mod went back to its prior value on disable"
else bad "restore: $(grep -o 'host control fov restored.*\|hc: toggle.*\|hc: fov hold.*' "$L" | paste -sd'|' -)"; fi

say "hostctl: menu leg (settings menu open from boot)"
D="$WORK/hc-mn"
hc_mods "$D" host-fx "mode = 1" "start = 60"
L="$(mktemp "$WORK/hc-mn.XXXXXX.log")"
OPENPETE_MENU_DEMO=1 run_game "$D" "$HC_FRAMES" > "$L" 2>&1
hc_keep "$L"
hc_walk "menu" "$L"

say "hostctl: holds leg (two mods holding turbo and rewind_hold)"
D="$WORK/hc-hd"
hc_mods "$D" - "mode = 4" "start = 60" "rewind_ticks = 20" "hold_role = 1"
cp -r "$D/hostctl-probe" "$D/hostctl-probe-b"
sed -i 's/^id      = "hostctl-probe"/id      = "hostctl-probe-b"/' "$D/hostctl-probe-b/mod.toml"
printf '%s\n' "mode = 4" "start = 60" "rewind_ticks = 20" "hold_role = 2" > "$D/hostctl-probe-b/config.toml"
printf '%s\n' hostctl-probe hostctl-probe-b > "$D/enabled.txt"
L="$(mktemp "$WORK/hc-hd.XXXXXX.log")"
OPENPETE_MODS_TOGGLE="1550:hostctl-probe:0" RUN_TIMEOUT=900 run_game "$D" 3400 --skip-to-level 10 --rewind 5 > "$L" 2>&1
hc_keep "$L"
if grep -q "hc: holds role=1 read t=10 turbo=1" "$L" && grep -q "hc: holds role=2 read t=20 turbo=1" "$L" &&
   grep -q "hc: holds role=1 read t=25 turbo=0" "$L"; then
    ok "holds: one mod's turbo release left the other's hold; turbo released when neither held"
else bad "holds: turbo reads: $(grep -o 'hc: holds role=[12] read.*' "$L" | paste -sd'|' -)"; fi
moved="$(grep -o 'rewind: seeks that moved: [0-9]*' "$L" | grep -o '[0-9]*$')"
if grep -q "hc: holds role=2 tick=[0-9]* rewind_hold 20 rc=0" "$L" &&
   grep -q "hc: holds role=1 tick=[0-9]* rewind_hold 5 rc=0" "$L" && [ "${moved:-0}" = 20 ]; then
    ok "holds: rewind_hold 20, then 5 from a second mod in the same tick, moved the timeline back 20 seeks"
else bad "holds: rewind_hold: $(grep -o 'hc: holds role=[12] tick=[0-9]* rewind_hold.*' "$L" | paste -sd'|' -), seeks moved ${moved:-none}"; fi
if grep -q "hc: holds rewind_hold range 0..149" "$L" && grep -q "hc: holds rewind_hold over the range rc=-1" "$L"; then
    ok "holds: rewind_hold's range is the 5 s window's 149 ticks; a write past it is refused"
else bad "holds: range: $(grep -o 'hc: holds rewind_hold.*' "$L" | paste -sd'|' -)"; fi
stage_b="$(grep -o 'mod:hostctl-probe-b: hostctl-probe: summary .*' "$L" | grep -o 'hold_stage=[0-9]*' | cut -d= -f2)"
turbo_b="$(grep -o 'mod:hostctl-probe-b: hostctl-probe: summary .*' "$L" | grep -o 'turbo_last=[-0-9]*' | cut -d= -f2)"
if grep -q "host control turbo restored for disabled mod hostctl-probe (rc 0)" "$L" &&
   [ "${stage_b:-0}" = 3 ] && [ "${turbo_b:-}" = 1 ] &&
   [ "$(grep -n 'hc: holds role=1 tick=[0-9]* turbo 1 rc=0' "$L" | tail -1 | cut -d: -f1)" -lt \
     "$(grep -n 'host control turbo restored for disabled mod hostctl-probe ' "$L" | head -1 | cut -d: -f1)" ]; then
    ok "holds: disabling the first mod released its turbo hold; the second mod's hold stayed"
else bad "holds: disable: stage_b=${stage_b:-none} turbo_b=${turbo_b:-none} $(grep -o 'host control turbo restored.*' "$L" | head -1)"; fi
