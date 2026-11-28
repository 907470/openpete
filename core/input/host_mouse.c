/* core/input/host_mouse.c - the host mouse channel. See the header. */

#include "openpete_host_mouse.h"
#include "openpete_env_rows.h"

#include "openpete_devui.h"
#include "openpete_fillpick.h"
#include "openpete_host_input.h"
#include "openpete_input_lock.h"
#include "openpete_keymap.h"
#include "openpete_rebind.h"
#include "openpete_log.h"
#include "openpete_menu.h"
#include "openpete_native_render.h"
#include "mod_vec.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- producer state (pump thread only) --------------------------------- */

static int   s_inited;
static openpete_mouse_state_t s_state;      /* event-derived */
static SDL_Window* s_fallback_window;
/* Fractional remainders of SDL's float relative motion, carried so the
 * integer count totals lose nothing over time. */
static float s_rem_x, s_rem_y;

/* ---- totals ------------------------------------------------------------ */

static _Atomic uint64_t s_press[OPENPETE_MOUSE_BUTTONS];
static _Atomic int64_t  s_motion[2];
static _Atomic int64_t  s_wheel;

/* ---- ownership / capture / requests ------------------------------------ */

/* One bit per OPENPETE_MOUSE_CAP_* owner, 64 owners per word. The word
 * list grows with the owner id, so a mod's owner id (MOD0 + its load
 * index) always has a bit however many mods are loaded. The bits are
 * only ever touched under s_capture_mx; readers ask s_capture_n, the
 * number of owners currently requesting capture, which needs no lock. */
static mod_fvec      s_capture_req;
static SDL_Mutex*    s_capture_mx;
static _Atomic int   s_capture_n;
static _Atomic int      s_captured;
static _Atomic int      s_menu_req;      /* 0 none, 1 = want closed, 2 = want open */
static _Atomic unsigned s_dbl_count;
static _Atomic int      s_shot_req;      /* the `shot` verb: a player screenshot */
static _Atomic unsigned s_pump_iter;

/* ---- probe ------------------------------------------------------------- */

static int s_probe;

/* ---- the switch -------------------------------------------------------- */

static _Atomic int s_enabled = 1;

/* Marks a pushed event as coming from the injection script rather than from a
 * physical device, so the switch can drop one and keep the other. SDL numbers
 * real mice from its device-id allocator (small positive values) and reserves
 * the top of the range for its own synthetic sources (touch, pen), so a value
 * below those reserved ids and far above any allocated one belongs to nothing
 * else. */
#define INJECT_MOUSE_ID ((SDL_MouseID)OPENPETE_INJECT_DEVICE_ID)

/* OPENPETE_MOUSE_INJECT_RAW=1 pushes the injected events unmarked, so the
 * switch sees them as coming from a physical device. It is the negative
 * control for the switch: the same script that moves the totals with the
 * switch on must move nothing with it off. */
static int s_inj_raw;

/** @brief Return the device id stamped on injected events.
 *
 * INJECT_MOUSE_ID normally, so the switch and the input lock can tell an
 * injected event from a physical one; 0 under OPENPETE_MOUSE_INJECT_RAW, which
 * makes injected events look physical. */
static SDL_MouseID inj_mouse_id(void)
{
    return s_inj_raw ? (SDL_MouseID)0 : INJECT_MOUSE_ID;
}

/* ---- injection --------------------------------------------------------- */

typedef enum {
    INJ_MOVE, INJ_DOWN, INJ_UP, INJ_CLICK2, INJ_REL, INJ_WHEEL, INJ_MENU, INJ_CAPTURE,
    INJ_SHOT, INJ_KEYDOWN, INJ_KEYUP, INJ_PAD, INJ_PADAXIS, INJ_REBIND, INJ_UNBIND,
    INJ_RESTORE, INJ_TEXT, INJ_CLOSE
} inj_verb_t;

typedef struct {
    unsigned   iter;     /* pump iteration, or milliseconds since init when is_ms */
    int        is_ms;
    inj_verb_t verb;
    float      a, b;
    int        button;   /* SDL_BUTTON_* for DOWN/UP/CLICK2; SDL_Scancode for KEYDOWN/KEYUP;
                          * SDL_GamepadButton for PAD; SDL_GamepadAxis for PADAXIS;
                          * the action for REBIND/UNBIND/RESTORE */
    int        slot;     /* REBIND/UNBIND: the source index, -1 to add */
    int        hold;     /* REBIND: a hold: source */
    char       text[32]; /* TEXT: the characters, `_` read as a space */
} inj_line_t;

static inj_line_t* s_inj;
static int         s_inj_n, s_inj_next;

/** @brief Map an injection-script button name to its SDL_BUTTON_* value.
 *
 * The names are left, middle, right, x1 and x2.
 * @return the SDL button number, or 0 for an unknown name. */
static int inj_button(const char* s)
{
    if (!strcmp(s, "left"))   return SDL_BUTTON_LEFT;
    if (!strcmp(s, "middle")) return SDL_BUTTON_MIDDLE;
    if (!strcmp(s, "right"))  return SDL_BUTTON_RIGHT;
    if (!strcmp(s, "x1"))     return SDL_BUTTON_X1;
    if (!strcmp(s, "x2"))     return SDL_BUTTON_X2;
    return 0;
}

/** @brief Map an injection-script pad button name to its SDL_GamepadButton.
 *
 * The face buttons take their positional names (south, east, west, north);
 * every other name is SDL's own (back, guide, start, dpup, misc1, ...).
 * @return the button, or SDL_GAMEPAD_BUTTON_INVALID for an unknown name. */
static int inj_pad_button(const char* s)
{
    if (!strcmp(s, "south")) return SDL_GAMEPAD_BUTTON_SOUTH;
    if (!strcmp(s, "east"))  return SDL_GAMEPAD_BUTTON_EAST;
    if (!strcmp(s, "west"))  return SDL_GAMEPAD_BUTTON_WEST;
    if (!strcmp(s, "north")) return SDL_GAMEPAD_BUTTON_NORTH;
    return (int)SDL_GetGamepadButtonFromString(s);
}

/** @brief Parse a `pad` line: a button name and 0|1, or an axis name and its value (-32768..32767).
 *
 * Either form switches the virtual pad to its scripted state at load, so it
 * holds still from the start of the run rather than running its synthetic
 * pattern until the first line.
 * @param L the line; its verb, button and value fields are written.
 * @param name the button or axis name.
 * @param value the button state or axis value.
 * @return 1 when the name is a button or an axis, else 0. */
static int inj_parse_pad(inj_line_t* L, const char* name, const char* value)
{
    L->a = (float)atoi(value);
    const SDL_GamepadAxis ax = SDL_GetGamepadAxisFromString(name);
    if (ax != SDL_GAMEPAD_AXIS_INVALID) {
        L->verb = INJ_PADAXIS;
        L->button = (int)ax;
        openpete_host_input_vpad_script_axis(L->button, 0);
        return 1;
    }
    L->verb = INJ_PAD;
    L->button = inj_pad_button(name);
    if (L->button == (int)SDL_GAMEPAD_BUTTON_INVALID) return 0;
    openpete_host_input_vpad_script_button(L->button, 0);
    return 1;
}

/** @brief Parse a binding-page verb: rebind <domain.action> <slot|add> [hold], unbind <domain.action> <slot>, restore <domain.action>.
 *
 * @param L the line; its verb, action, slot and hold fields are written.
 * @param verb the verb word.
 * @param n the number of words read (time and verb included).
 * @param arg1 the action, "pad.cross" or "host.pause".
 * @param arg2 the slot, or "add".
 * @param arg3 "hold" or empty.
 * @return 1 when the line is valid, 0 otherwise or for another verb. */
static int inj_parse_rebind(inj_line_t* L, const char* verb, int n, const char* arg1,
                            const char* arg2, const char* arg3)
{
    const int is_rebind = !strcmp(verb, "rebind"), is_unbind = !strcmp(verb, "unbind");
    if (!is_rebind && !is_unbind && strcmp(verb, "restore")) return 0;
    if (n < ((is_rebind || is_unbind) ? 4 : 3)) return 0;
    char domain[16];
    const char* dot = strchr(arg1, '.');
    if (!dot || (size_t)(dot - arg1) >= sizeof domain) return 0;
    memcpy(domain, arg1, (size_t)(dot - arg1));
    domain[dot - arg1] = '\0';
    L->button = openpete_keymap_find_action(domain, dot + 1);
    if (L->button < 0) return 0;
    L->verb = is_rebind ? INJ_REBIND : is_unbind ? INJ_UNBIND : INJ_RESTORE;
    L->slot = (!strcmp(arg2, "add") || !*arg2) ? -1 : atoi(arg2);
    L->hold = !strcmp(arg3, "hold");
    return 1;
}

/** @brief Parse a `text <characters>` line: one SDL text-input event, `_` read as a space.
 * @param L the line; its verb and text are written on a match.
 * @param verb the verb word.
 * @param n the number of words sscanf read (time and verb included).
 * @param arg1 the characters.
 * @return 1 when the line is a text line, else 0. */
static int inj_parse_text(inj_line_t* L, const char* verb, int n, const char* arg1)
{
    if (strcmp(verb, "text") != 0 || n < 3) return 0;
    L->verb = INJ_TEXT;
    snprintf(L->text, sizeof L->text, "%s", arg1);
    for (char* c = L->text; *c; c++)
        if (*c == '_') *c = ' ';
    return 1;
}

/** @brief Parse the close verb: a window-close request, no arguments.
 * @param L the line; written on a match.
 * @param verb the verb word.
 * @return 1 when the verb is close, else 0. */
static int inj_parse_close(inj_line_t* L, const char* verb)
{
    if (strcmp(verb, "close") != 0) return 0;
    L->verb = INJ_CLOSE;
    return 1;
}

/** @brief Parse the verbs with a parser of their own: the binding page's requests (inj_parse_rebind), text (inj_parse_text) and close (inj_parse_close).
 * @param L the line; written on a match.
 * @param verb the verb word.
 * @param n the number of words sscanf read (time and verb included).
 * @param arg1 the first argument word.
 * @param arg2 the second argument word.
 * @param arg3 the third argument word.
 * @return 1 when one of them parsed the line, else 0. */
static int inj_parse_own_line(inj_line_t* L, const char* verb, int n,
                              const char* arg1, const char* arg2, const char* arg3)
{
    return inj_parse_rebind(L, verb, n, arg1, arg2, arg3) || inj_parse_text(L, verb, n, arg1) ||
           inj_parse_close(L, verb);
}

/** @brief Parse a script line's verb and arguments into its injection line.
 *
 * One arm per verb of the OPENPETE_MOUSE_INJECT grammar (see inj_load). A
 * `pad` line also switches the virtual pad to its scripted state at load,
 * so it holds still from the start of the run.
 * @param L the line; its verb, button and value fields are written.
 * @param verb the verb word.
 * @param n the number of words sscanf read (time and verb included).
 * @param arg1 the first argument word.
 * @param arg2 the second argument word.
 * @param arg3 the third argument word.
 * @return 1 when the verb, its arity and its arguments are valid, else 0. */
static int inj_parse_verb(inj_line_t* L, const char* verb, int n,
                          const char* arg1, const char* arg2, const char* arg3)
{
    if (inj_parse_own_line(L, verb, n, arg1, arg2, arg3)) return 1;
    int ok = 1;
    if (!strcmp(verb, "move") && n == 4) {
        L->verb = INJ_MOVE; L->a = strtof(arg1, NULL); L->b = strtof(arg2, NULL);
    } else if (!strcmp(verb, "rel") && n == 4) {
        L->verb = INJ_REL; L->a = strtof(arg1, NULL); L->b = strtof(arg2, NULL);
    } else if ((!strcmp(verb, "down") || !strcmp(verb, "up") ||
                !strcmp(verb, "click2")) && n >= 3) {
        L->verb = !strcmp(verb, "down") ? INJ_DOWN
               : !strcmp(verb, "up")   ? INJ_UP : INJ_CLICK2;
        L->button = inj_button(arg1);
        ok = L->button != 0;
    } else if (!strcmp(verb, "wheel") && n >= 3) {
        L->verb = INJ_WHEEL; L->a = strtof(arg1, NULL);
    } else if (!strcmp(verb, "menu") && n >= 3) {
        L->verb = INJ_MENU; L->a = (float)atoi(arg1);
    } else if (!strcmp(verb, "capture") && n >= 3) {
        L->verb = INJ_CAPTURE; L->a = (float)atoi(arg1);
    } else if (!strcmp(verb, "shot")) {
        L->verb = INJ_SHOT;

    } else if ((!strcmp(verb, "keydown") || !strcmp(verb, "keyup")) && n >= 3) {
        /* The key is an SDL scancode name ("F", "O", "Escape"). */
        L->verb = !strcmp(verb, "keydown") ? INJ_KEYDOWN : INJ_KEYUP;
        L->button = (int)SDL_GetScancodeFromName(arg1);
        ok = L->button != (int)SDL_SCANCODE_UNKNOWN;
    } else if (!strcmp(verb, "pad") && n == 4) {
        ok = inj_parse_pad(L, arg1, arg2);
    } else {
        ok = 0;
    }
    return ok;
}

/** @brief Parse an OPENPETE_MOUSE_INJECT script into the s_inj line list.
 *
 * A line is `<when> <verb> [args]`; text from `#` to the end of the line is a
 * comment. `<when>` is a pump iteration or `<n>ms`. The verbs are move x y, rel
 * dx dy, down|up|click2 button, wheel notches, menu 0|1, capture 0|1, shot,
 * keydown|keyup with an SDL scancode name, pad with an SDL gamepad button
 * name and 0|1 or an SDL gamepad axis name and its value (the first
 * OPENPETE_INPUT_VGAMEPAD virtual pad), and the binding page's requests:
 * rebind <domain.action> <slot|add> [hold], unbind <domain.action> <slot>
 * and restore <domain.action>, text <characters> (one SDL text-input
 * event, `_` standing for a space), and close (a window-close request). A line with a bad time, verb, arity
 * or button name is logged and skipped. An unreadable file is logged and loads
 * nothing. Growth stops at the first failed allocation, keeping the lines
 * already read. Lines are read into a 256-byte buffer, so a longer line is
 * split.
 *
 * Logs the loaded line count. */
static void inj_load(const char* path)
{
    FILE* f = fopen(path, "r");
    if (!f) {
        OPL_ERROR_F("mouse", "OPENPETE_MOUSE_INJECT: cannot open %s", path);
        return;
    }
    char line[256];
    int lineno = 0;
    while (fgets(line, sizeof line, f)) {
        lineno++;
        char when[24] = {0}, verb[16] = {0}, arg1[32] = {0}, arg2[32] = {0}, arg3[32] = {0};
        char* hash = strchr(line, '#');
        if (hash) *hash = '\0';
        int n = sscanf(line, "%23s %15s %31s %31s %31s", when, verb, arg1, arg2, arg3);
        if (n < 2) continue;   /* blank or comment */
        inj_line_t L;
        memset(&L, 0, sizeof L);
        /* "<n>" is a pump iteration; "<n>ms" is wall time since init. The
         * pump rate differs by an order of magnitude between platforms (the
         * Windows pump returns from its 1 ms wait early), so a windowed
         * script that must land its lines in distinct host iterations is
         * written in ms; headless scripts, where the pump iteration is the
         * host iteration, stay exact. */
        {
            char* end = NULL;
            L.iter = (unsigned)strtoul(when, &end, 10);
            if (end && !strcmp(end, "ms")) L.is_ms = 1;
            else if (!end || *end) {
                OPL_ERROR_F("mouse", "OPENPETE_MOUSE_INJECT: %s:%d: bad time '%s'",
                            path, lineno, when);
                continue;
            }
        }
        const int ok = inj_parse_verb(&L, verb, n, arg1, arg2, arg3);
        if (!ok) {
            OPL_ERROR_F("mouse", "OPENPETE_MOUSE_INJECT: %s:%d: bad line: %s",
                        path, lineno, line);
            continue;
        }
        inj_line_t* grown = realloc(s_inj, sizeof *s_inj * (size_t)(s_inj_n + 1));
        if (!grown) break;
        s_inj = grown;
        s_inj[s_inj_n++] = L;
    }
    fclose(f);
    OPL_INFO_F("mouse", "OPENPETE_MOUSE_INJECT: %d lines from %s", s_inj_n, path);
}

static SDL_Window* mouse_window(void);

/** @brief Inject one scripted key press or release through both paths a real key reaches the process by.
 *
 * Pushes the SDL key event (the Escape and quit-key handling and the dev
 * overlay read events) and sets the key's held state in the polled
 * snapshot (every binding reads that). A pushed event never updates SDL's
 * own keyboard array, so the held state is carried by the host input
 * module. Under OPENPETE_MOUSE_INJECT_RAW the key is filed as physical
 * keyboard input and the event carries device id 0.
 * @param scancode SDL scancode.
 * @param down nonzero for a press, zero for a release. */
static void inj_push_key(int scancode, int down)
{
    openpete_host_input_inject_key(scancode, down, s_inj_raw);
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    ev.key.timestamp = SDL_GetTicksNS();
    ev.key.windowID = mouse_window() ? SDL_GetWindowID(mouse_window()) : 0;
    ev.key.which = (SDL_KeyboardID)inj_mouse_id();
    ev.key.scancode = (SDL_Scancode)scancode;
    ev.key.key = SDL_GetKeyFromScancode((SDL_Scancode)scancode, SDL_KMOD_NONE, false);
    ev.key.down = down ? true : false;
    SDL_PushEvent(&ev);
}

/** @brief Push one scripted window-close request for the mouse window, as the window manager's close button sends it.
 *
 * Not input: the input lock passes it, as it passes a real close. */
static void inj_push_close(void)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
    ev.window.timestamp = SDL_GetTicksNS();
    ev.window.windowID = mouse_window() ? SDL_GetWindowID(mouse_window()) : 0;
    SDL_PushEvent(&ev);
}

/** @brief Push one scripted SDL text-input event, marked as injected unless OPENPETE_MOUSE_INJECT_RAW is set.
 *
 * A text event carries no device id, so the mark is its `reserved` field
 * set to OPENPETE_INJECT_DEVICE_ID, which the input lock reads. The event
 * points at the script line's own buffer, which lives until exit.
 * @param text The characters. */
static void inj_push_text(const char* text)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_TEXT_INPUT;
    ev.text.timestamp = SDL_GetTicksNS();
    ev.text.windowID = mouse_window() ? SDL_GetWindowID(mouse_window()) : 0;
    ev.text.reserved = s_inj_raw ? 0u : OPENPETE_INJECT_DEVICE_ID;
    ev.text.text = text;
    SDL_PushEvent(&ev);
}

/** @brief Return the window that capture and injected events address.
 *
 * The native renderer's window when it has one, else the fallback window given
 * to openpete_host_mouse_init.
 * @return the window, or NULL when neither exists. */
static SDL_Window* mouse_window(void)
{
    SDL_Window* w = openpete_native_render_window();
    return w ? w : s_fallback_window;
}

/** @brief Push an SDL mouse-motion event that carries the injection device id.
 *
 * The event addresses the mouse window (or window 0 when there is none) and
 * reports the channel's current button mask.
 * @param x pointer x in window points.
 * @param y pointer y in window points.
 * @param xrel relative x motion.
 * @param yrel relative y motion. */
static void inj_push_motion(float x, float y, float xrel, float yrel)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_MOUSE_MOTION;
    ev.motion.timestamp = SDL_GetTicksNS();
    ev.motion.windowID = mouse_window() ? SDL_GetWindowID(mouse_window()) : 0;
    ev.motion.which = inj_mouse_id();
    ev.motion.state = (SDL_MouseButtonFlags)s_state.buttons;
    ev.motion.x = x;  ev.motion.y = y;
    ev.motion.xrel = xrel; ev.motion.yrel = yrel;
    SDL_PushEvent(&ev);
}

/** @brief Push an SDL mouse-button event that carries the injection device id.
 *
 * @param button SDL_BUTTON_* value.
 * @param down nonzero for a press, zero for a release.
 * @param clicks the event's click count. */
static void inj_push_button(int button, int down, int clicks)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    ev.button.timestamp = SDL_GetTicksNS();
    ev.button.windowID = mouse_window() ? SDL_GetWindowID(mouse_window()) : 0;
    ev.button.which = inj_mouse_id();
    ev.button.button = (Uint8)button;
    ev.button.down = down ? true : false;
    ev.button.clicks = (Uint8)clicks;
    ev.button.x = s_state.px; ev.button.y = s_state.py;
    SDL_PushEvent(&ev);
}

/** @brief Push an SDL vertical mouse-wheel event that carries the injection device id.
 *
 * The wheel direction is SDL_MOUSEWHEEL_NORMAL.
 * @param notches vertical travel in notches. */
static void inj_push_wheel(float notches)
{
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_MOUSE_WHEEL;
    ev.wheel.timestamp = SDL_GetTicksNS();
    ev.wheel.windowID = mouse_window() ? SDL_GetWindowID(mouse_window()) : 0;
    ev.wheel.which = inj_mouse_id();
    ev.wheel.direction = SDL_MOUSEWHEEL_NORMAL;
    ev.wheel.y = notches;
    ev.wheel.mouse_x = s_state.px; ev.wheel.mouse_y = s_state.py;
    SDL_PushEvent(&ev);
}

static Uint64 s_init_ticks_ms;

/* The sampled-line hold (inj_hold_active). Atomic because the pump
 * iteration that runs inj_step is the main thread's under the thread split
 * and the host loop's otherwise. */
static _Atomic int      s_hold_state;   /* 0 none; 1 a sampled line was pushed this pump iteration; 2 waiting past the base */
static _Atomic unsigned s_hold_base;    /* openpete_keymap_poll_count in the iteration after the push */
static _Atomic Uint64   s_hold_since;   /* when the line was pushed, ms */
enum { INJ_HOLD_CAP_MS = 10000 };   /* the longest a line waits for the keymap */

/** @brief Return whether a line's verb is read by the keymap or the menu at their poll rather than as an event: key, menu and virtual-pad lines.
 * @param verb the line's verb.
 * @return 1 for a sampled verb, else 0. */
static int inj_sampled(int verb)
{
    return verb == INJ_KEYDOWN || verb == INJ_KEYUP || verb == INJ_MENU || verb == INJ_PAD ||
           verb == INJ_PADAXIS;
}

/** @brief Return whether the next sampled line must wait: the keymap has not polled twice since the pump that delivered the previous one.
 *
 * The keymap samples the held keys once per poll, so a key down and up
 * delivered between two polls is never seen, and two menu requests between
 * two polls keep only the last. The base count is taken in the pump
 * iteration after the push, once the pump has delivered the line; two
 * polls past it include one that started after the delivery. Past
 * INJ_HOLD_CAP_MS without them the hold ends with a warning naming the line.
 * @param line the index of the line that would run next.
 * @return 1 while the line waits, else 0. */
static int inj_hold_active(int line)
{
    if (atomic_load(&s_hold_state) == 0) return 0;
    if (openpete_keymap_poll_count() - atomic_load(&s_hold_base) >= 2u) {
        atomic_store(&s_hold_state, 0);
        return 0;
    }
    if (SDL_GetTicks() - atomic_load(&s_hold_since) < INJ_HOLD_CAP_MS) return 1; /* clock-guard: wall */ /* the harness clock */
    OPL_WARN_F("mouse", "OPENPETE_MOUSE_INJECT: line %d: the keymap did not poll twice in %d ms after the line "
               "before it; the script continues", line, (int)INJ_HOLD_CAP_MS);
    atomic_store(&s_hold_state, 0);
    return 0;
}


/** @brief Fire every scripted injection line whose time has arrived.
 *
 * A line's time is a pump iteration or, for "<n>ms", milliseconds of wall
 * time since openpete_host_mouse_init. Lines are taken in file order, so a
 * line scripted for an earlier time than its predecessor fires late rather
 * than never. A key, menu or virtual-pad line ends the iteration's lines and
 * the next such line waits until the keymap has sampled it
 * (inj_hold_active), so a script keeps its order of polled states however
 * late the pump runs. Under OPENPETE_MOUSE_PROBE each fired line is logged.
 * @param iter the current pump iteration, counted from 1. */
static void inj_step(unsigned iter)
{
    const unsigned ms = (unsigned)(SDL_GetTicks() - s_init_ticks_ms); /* clock-guard: wall */ /* the harness clock */
    if (atomic_load(&s_hold_state) == 1) {
        atomic_store(&s_hold_base, openpete_keymap_poll_count());
        atomic_store(&s_hold_state, 2);
    }
    while (s_inj_next < s_inj_n) {
        const inj_line_t* L = &s_inj[s_inj_next];
        if ((L->is_ms ? ms : iter) < L->iter) break;
        if (inj_sampled((int)L->verb) && inj_hold_active(s_inj_next)) break;
        s_inj_next++;
        switch (L->verb) {
        case INJ_MOVE:
            inj_push_motion(L->a, L->b, L->a - s_state.px, L->b - s_state.py);
            break;
        case INJ_REL:
            inj_push_motion(s_state.px + L->a, s_state.py + L->b, L->a, L->b);
            break;
        case INJ_DOWN:   inj_push_button(L->button, 1, 1); break;
        case INJ_UP:     inj_push_button(L->button, 0, 1); break;
        case INJ_CLICK2:
            inj_push_button(L->button, 1, 2);
            inj_push_button(L->button, 0, 2);
            break;
        case INJ_WHEEL:  inj_push_wheel(L->a); break;
        case INJ_MENU:   openpete_host_mouse_request_menu(L->a != 0.0f); break;
        case INJ_CAPTURE:
            openpete_host_mouse_request_capture(OPENPETE_MOUSE_CAP_HARNESS,
                                                L->a != 0.0f);
            break;
        case INJ_SHOT:
            atomic_store_explicit(&s_shot_req, 1, memory_order_release);
            break;
        case INJ_KEYDOWN: inj_push_key(L->button, 1); break;
        case INJ_KEYUP:   inj_push_key(L->button, 0); break;
        case INJ_PAD:
            openpete_host_input_vpad_script_button(L->button, L->a != 0.0f);
            break;
        case INJ_PADAXIS:
            openpete_host_input_vpad_script_axis(L->button, (int)L->a);
            break;
        case INJ_REBIND: openpete_rebind_request_capture(L->button, L->slot, L->hold); break;
        case INJ_UNBIND: openpete_rebind_request_remove(L->button, L->slot); break;
        case INJ_RESTORE: openpete_rebind_request_restore(L->button); break;
        case INJ_TEXT:    inj_push_text(L->text); break;
        case INJ_CLOSE:   inj_push_close(); break;
        }
        if (s_probe)
            OPL_INFO_F("mouse", "inject iter=%u ms=%u line=%d verb=%d", iter, ms,
                       s_inj_next - 1, (int)L->verb);
        if (inj_sampled((int)L->verb)) {
            atomic_store(&s_hold_since, SDL_GetTicks());
            atomic_store(&s_hold_state, 1); /* clock-guard: wall */ /* the harness clock */
            break;
        }
    }
}

/* ---- init -------------------------------------------------------------- */

void openpete_host_mouse_init(struct SDL_Window* fallback_window)
{
    if (s_inited) return;
    s_fallback_window = fallback_window;
    const char* p = op_envrow_get("OPENPETE_MOUSE_PROBE");
    s_probe = (p && *p && *p != '0') ? 1 : 0;
    const char* raw = op_envrow_get("OPENPETE_MOUSE_INJECT_RAW");
    s_inj_raw = (raw && *raw && *raw != '0') ? 1 : 0;
    const char* inj = op_envrow_get("OPENPETE_MOUSE_INJECT");
    if (inj && *inj) inj_load(inj);
    SDL_Window* w = mouse_window();
    if (w) {
        int ww = 0, wh = 0;
        SDL_GetWindowSize(w, &ww, &wh);
        s_state.win_w = (float)ww; s_state.win_h = (float)wh;
    }
    s_init_ticks_ms = SDL_GetTicks(); /* clock-guard: wall */ /* the harness clock */
    s_inited = 1;
    if (s_probe)
        OPL_INFO_F("mouse", "probe on; window %gx%g points", s_state.win_w,
                   s_state.win_h);
}

void openpete_host_mouse_set_enabled(int on)
{
    atomic_store_explicit(&s_enabled, on ? 1 : 0, memory_order_relaxed);
}

int openpete_host_mouse_enabled(void)
{
    return atomic_load_explicit(&s_enabled, memory_order_relaxed);
}

int openpete_host_mouse_accepting(void)
{
    return openpete_host_mouse_enabled() && !openpete_input_lock_active();
}

int openpete_host_mouse_initialised(void) { return s_inited; }
int openpete_host_mouse_inject_active(void) { return s_inj_n > 0; }

/* ---- events ------------------------------------------------------------ */

/** @brief Refresh the state's window size in points from an event's window.
 *
 * A zero window id falls back to the mouse window. A missing window or a
 * non-positive size leaves the stored size unchanged.
 * @param window_id SDL window id carried by the event, or 0. */
static void refresh_window_size(Uint32 window_id)
{
    SDL_Window* w = window_id ? SDL_GetWindowFromID(window_id) : mouse_window();
    if (!w) return;
    int ww = 0, wh = 0;
    if (SDL_GetWindowSize(w, &ww, &wh) && ww > 0 && wh > 0) {
        s_state.win_w = (float)ww; s_state.win_h = (float)wh;
    }
}

/** @brief Add relative pointer motion to the motion totals, carrying the sub-count remainder.
 *
 * Adds the previous remainder, truncates toward zero to whole counts, adds
 * those atomically to the x and y totals and keeps the fraction in s_rem_x and
 * s_rem_y. Pump thread only. */
static void add_motion(float xrel, float yrel)
{
    float fx = xrel + s_rem_x, fy = yrel + s_rem_y;
    float ix = truncf(fx), iy = truncf(fy);
    s_rem_x = fx - ix; s_rem_y = fy - iy;
    if (ix != 0.0f)
        atomic_fetch_add_explicit(&s_motion[0], (int64_t)ix, memory_order_relaxed);
    if (iy != 0.0f)
        atomic_fetch_add_explicit(&s_motion[1], (int64_t)iy, memory_order_relaxed);
}

void openpete_host_mouse_handle_event(const union SDL_Event* evu)
{
    if (!s_inited || !evu) return;
    const SDL_Event* ev = (const SDL_Event*)evu;
    /* The switch drops pointer events from real devices. Window enter, leave,
     * focus and resize events carry no pointer data and stay, so the window
     * size the consumers read is current whichever way the switch is set. */
    if (!openpete_host_mouse_accepting()) {
        switch (ev->type) {
        case SDL_EVENT_MOUSE_MOTION:
            if (ev->motion.which != INJECT_MOUSE_ID) return;
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (ev->button.which != INJECT_MOUSE_ID) return;
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            if (ev->wheel.which != INJECT_MOUSE_ID) return;
            break;
        default: break;
        }
    }
    switch (ev->type) {
    case SDL_EVENT_MOUSE_MOTION:
        refresh_window_size(ev->motion.windowID);
        s_state.px = ev->motion.x; s_state.py = ev->motion.y;
        add_motion(ev->motion.xrel, ev->motion.yrel);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        int b = ev->button.button;
        if (b < 1 || b > OPENPETE_MOUSE_BUTTONS) break;
        unsigned bit = 1u << (b - 1);
        s_state.px = ev->button.x; s_state.py = ev->button.y;
        if (ev->type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
            s_state.buttons |= bit;
            atomic_fetch_add_explicit(&s_press[b - 1], 1u, memory_order_relaxed);
        } else {
            s_state.buttons &= ~bit;
        }
        break;
    }
    case SDL_EVENT_MOUSE_WHEEL: {
        float y = ev->wheel.y;
        if (ev->wheel.direction == SDL_MOUSEWHEEL_FLIPPED) y = -y;
        long long units = llroundf(y * (float)OPENPETE_MOUSE_WHEEL_UNIT);
        if (units)
            atomic_fetch_add_explicit(&s_wheel, (int64_t)units, memory_order_relaxed);
        break;
    }
    case SDL_EVENT_WINDOW_MOUSE_ENTER: s_state.in_window = 1; break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE: s_state.in_window = 0; break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        /* SDL applies relative mode only to the focused window and restores
         * it on focus gain; the probe records the transition so a capture
         * check across a focus change names its instant. */
        if (s_probe)
            OPL_INFO_F("mouse", "focus %s (capture requested=%d applied=%d)",
                       ev->type == SDL_EVENT_WINDOW_FOCUS_GAINED ? "gained" : "lost",
                       openpete_host_mouse_capture_requested(),
                       openpete_host_mouse_captured());
        break;
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        refresh_window_size(ev->window.windowID);
        break;
    default: break;
    }
}

/** @brief Whether two mouse states hold equal members; the struct's padding is not read.
 * @param a One state.
 * @param b The other.
 * @return 1 when every member compares equal. */
static int mouse_state_equal(const openpete_mouse_state_t* a, const openpete_mouse_state_t* b)
{
    return a->px == b->px && a->py == b->py && a->win_w == b->win_w && a->win_h == b->win_h
        && a->buttons == b->buttons && a->in_window == b->in_window;
}

void openpete_host_mouse_pump_iteration(void)
{
    if (!s_inited) return;
    unsigned it = atomic_fetch_add_explicit(&s_pump_iter, 1u, memory_order_relaxed) + 1u;

    /* Channel-on-change log, one line per iteration at most, describing the
     * previous iteration's events. */
    if (s_probe) {
        static openpete_mouse_state_t last;
        static uint64_t last_press[OPENPETE_MOUSE_BUTTONS];
        static int64_t  last_motion[2], last_wheel;
        uint64_t pr[OPENPETE_MOUSE_BUTTONS];
        int64_t mo[2], wh;
        int changed = !mouse_state_equal(&last, &s_state);
        for (int i = 0; i < OPENPETE_MOUSE_BUTTONS; i++) {
            pr[i] = atomic_load_explicit(&s_press[i], memory_order_relaxed);
            if (pr[i] != last_press[i]) changed = 1;
        }
        for (int i = 0; i < 2; i++) {
            mo[i] = atomic_load_explicit(&s_motion[i], memory_order_relaxed);
            if (mo[i] != last_motion[i]) changed = 1;
        }
        wh = atomic_load_explicit(&s_wheel, memory_order_relaxed);
        if (wh != last_wheel) changed = 1;
        if (changed) {
            OPL_INFO_F("mouse", "iter=%u pos=%g,%g win=%gx%g mask=0x%x in=%d "
                       "press=%llu/%llu/%llu/%llu/%llu dx=%lld dy=%lld wheel=%lld "
                       "owned=%d captured=%d",
                       it - 1u, s_state.px, s_state.py, s_state.win_w, s_state.win_h,
                       s_state.buttons, (int)s_state.in_window,
                       (unsigned long long)pr[0], (unsigned long long)pr[1],
                       (unsigned long long)pr[2], (unsigned long long)pr[3],
                       (unsigned long long)pr[4], (long long)mo[0], (long long)mo[1],
                       (long long)wh, openpete_host_mouse_owned(),
                       openpete_host_mouse_captured());
            last = s_state;
            memcpy(last_press, pr, sizeof pr);
            memcpy(last_motion, mo, sizeof mo);
            last_wheel = wh;
        }
    }

    inj_step(it);
}

unsigned openpete_host_mouse_pump_iterations(void)
{
    return atomic_load_explicit(&s_pump_iter, memory_order_relaxed);
}

void openpete_host_mouse_producer_read(openpete_mouse_state_t* out)
{
    if (out) *out = s_state;
}

/* ---- totals ------------------------------------------------------------ */

uint64_t openpete_host_mouse_press_total(int b)
{
    if (b < 0 || b >= OPENPETE_MOUSE_BUTTONS) return 0;
    return atomic_load_explicit(&s_press[b], memory_order_relaxed);
}

int64_t openpete_host_mouse_motion_total(int axis)
{
    if (axis < 0 || axis > 1) return 0;
    return atomic_load_explicit(&s_motion[axis], memory_order_relaxed);
}

int64_t openpete_host_mouse_wheel_total(void)
{
    return atomic_load_explicit(&s_wheel, memory_order_relaxed);
}

/* ---- ownership --------------------------------------------------------- */

/** @brief Return whether the dev overlay owns the mouse: it is open, or imgui wants the mouse.
 *
 * @return nonzero when the overlay owns the mouse. */
static int devui_owner(void)
{
    return openpete_devui_is_open() || openpete_devui_wants_mouse();
}

int openpete_host_mouse_owned(void)
{
    if (devui_owner()) return OPENPETE_MOUSE_OWNED_DEVUI;
    if (openpete_menu_is_open()) return OPENPETE_MOUSE_OWNED_MENU;
    return OPENPETE_MOUSE_OWNED_NONE;
}

/* ---- capture ----------------------------------------------------------- */

void openpete_host_mouse_request_capture(int owner, int on)
{
    size_t word = (size_t)owner >> 6;
    uint64_t bit = (uint64_t)1 << ((unsigned)owner & 63u);
    uint64_t* w;
    int was;
    if (owner < 0) return;
    if (!s_capture_mx) {
        SDL_Mutex* mx = SDL_CreateMutex();
        if (!mx) return;
        /* Two first requests can race here; the loser drops its mutex
         * and uses the winner's. */
        if (SDL_CompareAndSwapAtomicPointer((void**)&s_capture_mx, NULL, mx)
            == false)
            SDL_DestroyMutex(mx);
    }
    SDL_LockMutex(s_capture_mx);
    if (!s_capture_req.elem_size)
        /* Census unit is words: the request set used to be exactly one
         * 64-bit word, which is why owner ids above 63 had no bit. */
        mod_fvec_init(&s_capture_req, sizeof(uint64_t), 1, "mouse_cap_bits",
                      1);
    if (mod_fvec_count(&s_capture_req) <= word &&
        mod_fvec_resize(&s_capture_req, word + 1) != 0) {
        SDL_UnlockMutex(s_capture_mx);
        return;
    }
    w = (uint64_t*)mod_fvec_at(&s_capture_req, word);
    was = (*w & bit) != 0;
    if (on && !was) {
        *w |= bit;
        atomic_fetch_add_explicit(&s_capture_n, 1, memory_order_relaxed);
    } else if (!on && was) {
        *w &= ~bit;
        atomic_fetch_sub_explicit(&s_capture_n, 1, memory_order_relaxed);
    }
    SDL_UnlockMutex(s_capture_mx);
}

int openpete_host_mouse_capture_requested(void)
{
    return atomic_load_explicit(&s_capture_n, memory_order_relaxed) != 0;
}

int openpete_host_mouse_captured(void)
{
    return atomic_load_explicit(&s_captured, memory_order_relaxed);
}

void openpete_host_mouse_apply_capture(void)
{
    if (!s_inited) return;
    /* The fill-tag inspector is excluded outright: under relative mode imgui
     * still receives the clamped pointer, and a WantCaptureMouse flip as it
     * drifts over the panel would release and re-capture in a loop. */
    int want = openpete_host_mouse_accepting()
            && openpete_host_mouse_capture_requested()
            && !openpete_menu_is_open()
            && !devui_owner()
            && !openpete_fillpick_active();
    static int applied = -1;
    if (want == applied) return;
    SDL_Window* w = mouse_window();
    if (!w) return;
    if (!SDL_SetWindowRelativeMouseMode(w, want ? true : false))
        OPL_WARN_F("mouse", "relative mode %d: %s", want, SDL_GetError());
    applied = want;
    atomic_store_explicit(&s_captured, want, memory_order_relaxed);
    if (s_probe)
        OPL_INFO_F("mouse",
                   "capture %s (req_owners=%d menu=%d devui=%d fillpick=%d enabled=%d)",
                   want ? "on" : "off",
                   atomic_load_explicit(&s_capture_n, memory_order_relaxed),
                   openpete_menu_is_open(), devui_owner(),
                   openpete_fillpick_active(), openpete_host_mouse_accepting());
}

/* ---- menu request ------------------------------------------------------ */

void openpete_host_mouse_request_menu(int open)
{
    atomic_store_explicit(&s_menu_req, open ? 2 : 1, memory_order_release);
}

int openpete_host_mouse_take_menu_request(int* open)
{
    int r = atomic_exchange_explicit(&s_menu_req, 0, memory_order_acq_rel);
    if (!r) return 0;
    if (open) *open = (r == 2);
    return 1;
}

int openpete_host_mouse_take_screenshot_request(void)
{
    return atomic_exchange_explicit(&s_shot_req, 0, memory_order_acq_rel);
}

/* ---- double-click gate ------------------------------------------------- */

int openpete_host_mouse_double_click_allowed(void)
{
    return !openpete_menu_is_open()
        && !openpete_keymap_capture_active()
        && !openpete_host_mouse_capture_requested()
        && !openpete_keymap_mouse_left_bound();
}

void openpete_host_mouse_double_click_engaged(void)
{
    unsigned n = atomic_fetch_add_explicit(&s_dbl_count, 1u, memory_order_relaxed) + 1u;
    if (s_probe) OPL_INFO_F("mouse", "double-click fullscreen engaged (count=%u)", n);
}

unsigned openpete_host_mouse_double_click_count(void)
{
    return atomic_load_explicit(&s_dbl_count, memory_order_relaxed);
}

/* ---- probe ------------------------------------------------------------- */

int openpete_host_mouse_probe(void) { return s_probe; }

void openpete_host_mouse_probe_log(const char* consumer, const char* fmt, ...)
{
    if (!s_probe) return;
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    OPL_INFO_F("mouse", "%s: %s", consumer ? consumer : "?", msg);
}
