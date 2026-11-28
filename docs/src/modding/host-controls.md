# Host controls

Api 13 lets a code mod read and drive the engine's own controls: the
settings the dev overlay and the settings menu edit (LOD, fog, FOV,
aspect, mute), the pacing controls (pause, single tick step, turbo, tick
scale, runahead) and the host actions the keymap fires (screenshot,
savestate save and load, free camera, level warp, quit). Each one is a
[host control](glossary.md#host-control), named by a stable id. The
[control-id reference](reference/host-controls.md) lists every id with
its type, class, values, games and builds; the entries are in the
[API reference](reference/api.md#host-controls).

## Ids and handles

A mod resolves the ids it uses once, at entry, and keeps the handles:

``` c
static openpete_mod_hc_t h_pause, h_fov;

/* at entry */
h_pause = api->host_control_find(self, "pause");
h_fov   = api->host_control_find(self, "fov");     /* -1: not on this game or build */
```

A handle is an index into this session's control table, valid for the
whole session; another session or build may number the controls
differently. `host_control_count` and `host_control_info_at` enumerate
them, and `info_at` fills `openpete_mod_host_control_t` with the id, the
display label and section, the type, the flags, the token count and the
range. A renamed control keeps its old id as an alias that
`host_control_find` resolves.

`host_control_find` returns -1 for an id the running game or build does
not carry. Debug-block controls such as `hide_hud` are absent from shipped
builds.

## Values

| Type | Read | Write |
|---|---|---|
| BOOL | `get_num`: 0 or 1 | `set_num`: 0 or 1 |
| INT | `get_num` | `set_num`: an integral value in range |
| FLOAT | `get_num` | `set_num`: a finite value in range |
| ENUM | `get_str`: the token; `get_num`: the token's index | `set_str`: a token; `set_num`: an index |
| STRING | `get_str` | `set_str`; a row with a vocabulary takes its tokens, a comma list for `render_paths` |
| ACTION | `ready`: 1 when it can run | `fire` |

A call outside the table returns -1. A range of 0 to 0 means no range.
`fov` also takes 0, the game's own projection, beside its 30 to 120
degree range.

An ENUM row is addressed by token, never by the display text the overlay
shows. `host_control_token` lists the tokens; a token's index is valid for
the session only, so a mod stores and compares tokens. `custom_level`'s
tokens follow the custom levels the enabled mods register, and a mod reads
them again after a mod set change.

A read returns the value the row holds now. A write or fire queues a
request and returns 0 for "queued", not "applied": the row's own setter or
the action's gate can still refuse it when it applies, and each such
refusal is logged once per mod and row. A mod sees the result by reading
the row after the apply point.

`OPENPETE_MOD_ERR_UNSUPPORTED` (-2) marks a control the running game does
not serve: a `camlock` read or write and the camera-lock pose entries on
Spyro 2 and 3.

## When a request applies

Every writer of a control (mods, the dev overlay, the settings menu, the
engine restoring a disabled mod's writes) appends to one queue. The
[drain](glossary.md#drain) at the top of every
[host-loop iteration](glossary.md#host-loop-iteration) applies the queue
in the order the requests were made, across controls and writers, before
the pacer decides whether a tick is due. `set(warp_level)` then
`fire(warp_go)` warps to the level just written.

- A firing of an action a key drives (`frame_step`, `screenshot`,
  `state_save` and the others) is handed to that key's site in the host
  loop and runs there in the same iteration, behind the gate the key
  passes. A firing that site refuses is dropped.
- A request made from an override applies at the next drain, after the
  tick that made it.
- A request made from a [host hook](glossary.md#host-hook) applies at the next iteration's drain.
  One made from a present hook, a UI section, a refine callback or a mod
  thread applies at the next drain after the call; which tick that
  precedes depends on the present rate.
- `camlock_pose_set` bypasses the queue: the pose replaces the camera
  lock's at the next scene extraction.

## Classes and contexts

Each control has a class, reported in `openpete_mod_host_control_t::flags`
and read at the call:

- Presentation (`OPENPETE_MOD_HC_PRESENTATION`): the control's effect
  never reaches gameplay-readable guest state.
- Pace (`OPENPETE_MOD_HC_PACE`): `pause`, `frame_step`, `turbo`,
  `tick_scale`, `runahead`. They change when ticks run, not what a tick
  computes.
- Gameplay (neither flag): every other control. `camlock` is gameplay
  class while the free camera is engaged or an engage is pending, since
  engaging the lock disengages the free camera, and presentation class
  otherwise.

The class decides where a mod may write or fire the control:

| Context | Presentation and pace | Gameplay | Reads, `find`, `info_at`, `token`, `ready` |
|---|---|---|---|
| The entry point, an override, a toggle hook: [committed tick](glossary.md#committed-tick), mod with no `runahead` posture | queued | queued | legal |
| The same, mod with a `runahead` posture | queued | -1 | legal |
| The same, [speculative tick](glossary.md#speculative-tick) | no-op, returns 0 | -1 | legal |
| The same, [rewind-replay tick](glossary.md#rewind-replay-tick) | no-op, returns 0 | no-op, returns 0 (no posture); -1 (a posture) | legal |
| Present hook, UI section, refine callback, host hook, a thread the mod started | queued | -1 | legal |
| Shutdown hook, save-record callback, and any hook or section run inside one | -1 | -1 | -1 |

- A gameplay request from anywhere but a committed tick would land on a
  tick that depends on the machine's present rate or on speculation.
- A disabled mod's writes and fires return -1, except inside its own
  toggle-off hook.
- A read from tick context marks a bug-report recording as dependent on
  mod input, as `binding_down` does: host state is not restored by rewind
  or runahead, so a tick hook that branches on it diverges from a replay.
- A host-control write is a host effect. A mod that writes presentation or
  pace controls declares `runahead = "host-fx"`; one that declares
  `"pure"` and writes gets one warning in the log. A mod that needs
  gameplay controls declares no `runahead` posture and runs with runahead
  off while it is enabled.

`register_host_hook` is legal from the entry point, overrides and toggle
hooks. `camlock_pose_set` follows the presentation column and
`freecam_pose_set` the gameplay column; both pose reads follow the reads
column.

## Holds

`turbo` and `rewind_hold` carry `OPENPETE_MOD_HC_HOLD`. A mod's write to
one is that mod's own hold: a later write by the same mod replaces it, a
write of 0 releases it, and disabling the mod releases it. Another mod's
hold and the key are untouched. A read returns the largest of the key's
value and every mod's hold.

- `turbo`: `set_num(1)` holds turbo, `set_num(0)` releases this mod's
  hold. Turbo runs while the key or any mod holds it.
- `rewind_hold`: `set_num(N)` holds the rewind for N ticks back. Each
  seek that moves the timeline counts every hold down by one, a deferred
  seek keeps the counts, and an exhausted rewind window releases every
  hold. The range is 0 to the ticks the rewind window holds,
  floor(`--rewind` seconds x 1125000/37609): 149 at `--rewind 5`. With
  rewind off the range is 0 and the control is not writable.

## Pausing and resuming

Overrides stop while the game is paused, and so do present hooks on
headless runs, where the paused game draws no presents. A mod that pauses
the game from an override resumes it from a host hook:
a callback that runs once per host-loop iteration on the sim thread,
after the drain, while the game runs and while it is paused, headless or
windowed.

``` c
api->register_host_hook(self, on_host);   /* entry or tick context; NULL clears it */
```

A host hook gets no `CPUState`: guest access, `api->call`, `base()`, bus
calls and registration are refused there. It writes presentation and pace
controls; gameplay controls are refused. It runs only while its mod is
enabled, and a hot reload drops it until the new entry registers again.

The mod below pauses at its 600th tick, steps ten ticks one per host-loop
iteration, then resumes. `pause` and `frame_step` are pace controls, so its
manifest declares `runahead = "host-fx"`.

``` c
#include <openpete_mod_api.h>

static const openpete_mod_api_t* g_api;
static openpete_mod_t*           g_self;
static openpete_mod_hc_t         h_pause, h_step;
static unsigned                  s_ticks;
static int                       s_steps_left = -1;   /* -1: not started */

static void on_tick(CPUState* cpu) {
    if (++s_ticks == 600u && s_steps_left < 0) {
        g_api->host_control_set_num(g_self, h_pause, 1.0);   /* applies at the next drain */
        s_steps_left = 10;
    }
    g_api->base(cpu);
}

static void on_host(openpete_mod_t* self) {
    double paused = 0.0;
    if (s_steps_left < 0) return;
    if (g_api->host_control_get_num(self, h_pause, &paused) != 0 || paused == 0.0)
        return;                                       /* the pause has not applied yet */
    if (s_steps_left > 0) {
        if (g_api->host_control_ready(self, h_step) == 1 &&
            g_api->host_control_fire(self, h_step) == 0)
            s_steps_left--;
        return;
    }
    g_api->host_control_set_num(self, h_pause, 0.0);
    s_steps_left = -1;
}

int openpete_mod_entry(const openpete_mod_api_t* api, openpete_mod_t* self) {
    g_api = api;
    g_self = self;
    h_pause = api->host_control_find(self, "pause");
    h_step  = api->host_control_find(self, "frame_step");
    if (h_pause < 0 || h_step < 0) return -1;
    if (api->register_host_hook(self, on_host) != 0) return -1;
#if OPENPETE_GAME_SPYRO1
    return api->override_name(self, "CameraUpdate", on_tick);
#else
#error "bind the game's per-tick camera update for this game"
#endif
}
```

`frame_step`'s `ready` reads 0 while the game is not paused, and a mod's
firing skips the key's repeat delay. The stepped ticks run the override
too, so `s_ticks` counts them.

### The bug-report tester note

While a tester types a bug-report note, the note holds the game paused
through the same pause state, and resumes it on close when it paused it.
In that window a mod's `pause` write returns -1, and the restore of a
disabled mod's `pause` waits until the note closes.

## Cameras

`freecam_pose_set` places the free camera, engaging it when it is
disengaged; `camlock_pose_set` sets the camera lock's pose (Spyro 1). Both
take `openpete_mod_cam_pose_t`: world position in game units, angles 4096
per turn, and a `present` mask naming the fields the call carries. An
absent position, yaw or pitch keeps the camera's value; an absent roll is
0.

- The free camera freezes the game's camera follow and writes the guest
  camera bytes, so placing it is a gameplay request: legal only from a
  committed tick in tick context, by a mod with no `runahead` posture. An
  engage goes through the free-camera key's path and is refused while a
  [bk2](glossary.md#bk2) replays or records. Applying a pose clears the
  rewind history.
- `freecam_pose_get` with the `cpu` a tick hook received returns the pose
  the drive stamped on the latest tick, committed, speculative or
  rewind-replay; called before the drive runs in the current tick, that is
  the previous tick's pose. With `cpu` NULL, or from any other context, it
  returns the last committed pose. It returns -1 while the free camera is
  disengaged and before the first stamp after an engage.
- `camlock_pose_set` writes a pose the lock takes at the next scene
  extraction; the last set before an extraction wins. A set while the lock
  is disengaged waits for the `camlock` control to engage it. The lock has
  no roll: a set carrying a nonzero roll returns -1.
- `camlock_pose_get` returns -1 until the engaged lock has latched a pose.

## A mod's writes and its disable

- A mod's write is never saved to the player's settings: the overlay's
  Save and the settings writer skip a control whose value equals the value
  a mod last wrote to it. Once the player or another non-mod writer
  changes the control, it saves as usual and the mod's record of it is
  dropped.
- Per mod and control the engine keeps the value before the mod's first
  write and the value the mod last wrote, for the session only.
- When a mod is disabled, its toggle-off hook runs first and may still
  make requests. At the next drain, after those requests, the engine
  restores each control the mod wrote to its value before the mod's first
  write, but only while the control still holds the mod's last value. A
  hold control is released. An action has nothing to restore. When the
  free camera was engaged by the mod's pose set, the restore disengages
  it.
- When mod A is disabled while a later writer B holds the control, A's
  earlier value passes to B's record, so disabling B restores the value
  from before either mod wrote.
- Each applied write raises the control's toast, coalesced per control
  and rate-limited per mod as `notify` is. A gameplay write marks a
  bug-report recording; a [bk2](glossary.md#bk2) does not record mod
  host-control calls, so a movie recorded with a mod replays with that
  mod, which makes the same calls.
- A `quit` firing is logged with the mod's id.
