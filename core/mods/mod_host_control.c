// core/mods/mod_host_control.c - the api 13 host-control entries: a mod's
// id-keyed reads, queued writes and fires of the knob registry rows on the
// mod surface, the free-camera and camera-lock pose entries, the host hook,
// and the session ledger that keeps a mod's writes out of the saved
// settings and restores them when the mod is disabled.
//
// Writes and fires enter the knob request queue (knob_request.c) and apply
// at the host loop's drain. Whether a call may write a row is decided from
// the row's effect class and the calling thread's dispatch site
// (openpete_mods_site_now): gameplay rows only from tick context on a
// committed tick, by a mod with no runahead posture; presentation and pace
// rows from every context but a shutdown hook and a save-record callback,
// as no-ops on a speculative or rewind-replay tick.

#include "mod_host_control.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "game_extras.h"
#include "mod_bus.h"
#include "openpete_bugrec.h"
#include "openpete_bugreport.h"
#include "openpete_camlock.h"
#include "openpete_fiber.h"
#include "openpete_freecam.h"
#include "openpete_knobs.h"
#include "openpete_log.h"
#include "openpete_mods.h"
#include "openpete_osd.h"
#include "openpete_rewind.h"
#include "openpete_thread_roles.h"
#include "openpete.h"

/* Handles the table holds; the registry has room for fewer rows. */
#define HC_MAX 640
/* Ledger entries: one per (mod, row) a mod wrote. */
#define HC_LEDGER_MAX 256
/* Per-mod records (host hook, log-once flags). */
#define HC_MODS_MAX 64
/* Row refusals logged once per (mod, row). */
#define HC_LOGGED_MAX 256

/* ---- shared state ----------------------------------------------------
 * One mutex guards the handle table, the ledger, the per-mod records and
 * the log-once set: producers on any thread and the drain on the sim
 * thread touch them. Never held across a row getter or setter call. */
static const op_lock_cap_t s_hc_lock;
static SDL_Mutex     *s_mx;
static atomic_int  s_mx_once;

/** @brief Lock the module's mutex, creating it on first use from any thread. */
static void hc_lock(void) OP_ACQUIRE_CAP(s_hc_lock) OP_NO_THREAD_SAFETY_ANALYSIS
{
    if (atomic_load_explicit(&s_mx_once, memory_order_acquire) != 2) {
        if (atomic_compare_exchange_strong(&s_mx_once, &(int){0}, 1)) {
            s_mx = SDL_CreateMutex();
            atomic_store_explicit(&s_mx_once, 2, memory_order_release);
        } else {
            while (atomic_load_explicit(&s_mx_once, memory_order_acquire) != 2) SDL_Delay(0);
        }
    }
    SDL_LockMutex(s_mx);
}

/** @brief Unlock the module's mutex. */
static void hc_unlock(void) OP_RELEASE_CAP(s_hc_lock) OP_NO_THREAD_SAFETY_ANALYSIS { SDL_UnlockMutex(s_mx); }

/* The append-only handle table: handle i names s_ids[i] for the session. */
static const char *s_ids[HC_MAX] OP_GUARDED_BY_CAP(s_hc_lock);
static int         s_id_n OP_GUARDED_BY_CAP(s_hc_lock);
static size_t      s_rows_seen OP_GUARDED_BY_CAP(s_hc_lock);   /* registry row count at the last refresh */

/* One ledger entry: a mod's write to a row, for the save filter and the
 * restore on disable. */
typedef struct {
    const char *mod;             /* mod id */
    const char *row;             /* row id */
    int         is_str;
    double      prior_num, last_num;
    char        prior_str[KNOB_STR_MAX], last_str[KNOB_STR_MAX];
    int         last_set;        /* the mod's write has applied */
} hc_ledger_t;
static hc_ledger_t s_ledger[HC_LEDGER_MAX] OP_GUARDED_BY_CAP(s_hc_lock);
static int         s_ledger_n OP_GUARDED_BY_CAP(s_hc_lock);

/* Per-mod record. */
typedef struct {
    openpete_mod_t      *mod;
    openpete_mod_host_fn host_fn;
    int                  pure_logged;
} hc_mod_t;
static hc_mod_t s_mods[HC_MODS_MAX] OP_GUARDED_BY_CAP(s_hc_lock);
static int      s_mod_n OP_GUARDED_BY_CAP(s_hc_lock);

/* (mod, row) pairs whose refusal at the drain was logged. */
static struct { const char *mod, *row; } s_logged[HC_LOGGED_MAX] OP_GUARDED_BY_CAP(s_hc_lock);
static int s_logged_n OP_GUARDED_BY_CAP(s_hc_lock);

/* Per handle: canonical tick + 1 of the last gameplay firing, 0 for none. */
static unsigned s_fire_tick[HC_MAX] OP_GUARDED_BY_CAP(s_hc_lock);

/* Engagement counters for the runtime leg's report. */
static _Atomic unsigned long long s_n_queued, s_n_applied, s_n_refused, s_n_restored,
    s_n_host_runs;

/* ---- handles ------------------------------------------------------------ */

/** @brief Report whether a row belongs in the handle table: on the mod surface, or restart-only and otherwise eligible (readable, never writable). */
static int hc_row_listed(const knob_desc_t *k)
{
    if (!k || knob_is_env_row(k) || (k->flags & KNOB_FLAG_NO_MOD)) return 0;
    return k->mut == KNOB_LIVE || k->mut == KNOB_RESTART_ONLY;
}

/** @brief Append the registry rows the table does not hold yet; the caller holds the mutex. */
static void hc_refresh_locked(void) OP_REQUIRES_CAP(s_hc_lock)
{
    size_t n = 0;
    const knob_desc_t *ks = knob_registry(&n);
    if (n == s_rows_seen) return;
    s_rows_seen = n;
    for (size_t i = 0; i < n && s_id_n < HC_MAX; i++) {
        if (!hc_row_listed(&ks[i])) continue;
        int have = 0;
        for (int j = 0; j < s_id_n && !have; j++) have = !strcmp(s_ids[j], ks[i].id);
        if (!have) s_ids[s_id_n++] = ks[i].id;
    }
}

/** @brief Resolve a handle to its registry row, or NULL for a bad handle or a row the build no longer carries. */
static knob_desc_t *hc_row(openpete_mod_hc_t h)
{
    hc_lock();
    hc_refresh_locked();
    const char *id = (h >= 0 && h < s_id_n) ? s_ids[h] : NULL;
    hc_unlock();
    return id ? knob_registry_find(id) : NULL;
}

/* ---- context ------------------------------------------------------------ */

typedef enum {
    HC_REFUSE = 0,   /* shutdown hook, save-record callback: every call -1 */
    HC_TICK,         /* tick context */
    HC_OTHER         /* present hook, UI section, refine, host hook, mod thread */
} hc_ctx_t;

/** @brief Classify the calling thread's dispatch site for the host-control rules.
 *
 * A shutdown hook, a save-record callback and every site opened under one
 * refuse; a site of tick kind opened under another non-tick site is HC_OTHER. */
static hc_ctx_t hc_ctx(void)
{
    const openpete_mods_site_t site = openpete_mods_site_now();
    if (site.refuse) return HC_REFUSE;
    switch (site.ctx) {
    case OPENPETE_MODS_CTX_GUEST:
        return openpete_mods_site_frames(OPENPETE_MODS_FRAME_OVERRIDE) > 0 ? HC_TICK
                                                                            : HC_OTHER;
    case OPENPETE_MODS_CTX_ENTRY:
    case OPENPETE_MODS_CTX_RELOAD_ENTRY:
    case OPENPETE_MODS_CTX_TOGGLE:
    case OPENPETE_MODS_CTX_LEVEL:
        return site.tick ? HC_TICK : HC_OTHER;
    default:
        return HC_OTHER;
    }
}

/** @brief Find or add the per-mod record; the caller holds the mutex. */
static hc_mod_t *hc_mod_locked(openpete_mod_t *self) OP_REQUIRES_CAP(s_hc_lock)
{
    for (int i = 0; i < s_mod_n; i++)
        if (s_mods[i].mod == self) return &s_mods[i];
    if (s_mod_n >= HC_MODS_MAX) return NULL;
    hc_mod_t *m = &s_mods[s_mod_n++];
    memset(m, 0, sizeof *m);
    m->mod = self;
    return m;
}

/** @brief Report whether the running game serves the camera lock (Spyro 1). */
static int hc_camlock_served(void)
{
    const char *g = game_get_id();
    return g && !strcmp(g, "spyro-1");
}

/** @brief Return the effect class a write of the row takes now.
 *
 * The `camlock` row is gameplay class while the free camera is engaged or an
 * engage is pending, since its engage disengages the free camera; with the
 * free camera off it only locks the presented view, presentation class. */
static knob_effect_t hc_effect(const knob_desc_t *k)
{
    if (!strcmp(k->id, "camlock"))
        return (openpete_freecam_active() || openpete_freecam_pending_active() == 1)
                   ? KNOB_EFFECT_GAMEPLAY : KNOB_EFFECT_PRESENTATION;
    return (knob_effect_t)k->effect;
}

/** @brief Log once per mod that a `runahead = "pure"` mod made a host-control write, which is a host effect. */
static void hc_note_pure(openpete_mod_t *self)
{
    if (mod_owner_posture(self) != 'p') return;
    hc_lock();
    hc_mod_t *m = hc_mod_locked(self);
    const int first = m && !m->pure_logged;
    if (m) m->pure_logged = 1;
    hc_unlock();
    if (first)
        OPL_WARN_F(mod_owner_tag(self), "host-control write from a mod that declares "
                   "runahead = \"pure\": a host-control write is a host effect; "
                   "declare \"host-fx\"");
}

/* The outcome of the context and class test for a write or fire. */
typedef enum { HC_GO = 0, HC_NOOP, HC_DENY } hc_verdict_t;

/** @brief Decide whether a write or fire of a row from this context is queued, a no-op, or refused.
 * @param self The calling mod.
 * @param k The row.
 * @param what The entry name for the refusal line. */
static hc_verdict_t hc_write_verdict(openpete_mod_t *self, const knob_desc_t *k,
                                     const char *what)
{
    const hc_ctx_t ctx = hc_ctx();
    const char *why = NULL;
    if (ctx == HC_REFUSE) why = "refused in a shutdown hook or save-record callback";
    else if (!mod_owner_enabled(self) &&
             openpete_mods_site_now().ctx != OPENPETE_MODS_CTX_TOGGLE)
        why = "refused: the mod is disabled";
    if (why) {
        OPL_DEBUG_F(mod_owner_tag(self), "%s(%s) %s", what, k->id, why);
        return HC_DENY;
    }
    hc_note_pure(self);
    if (hc_effect(k) != KNOB_EFFECT_GAMEPLAY) {
        if (ctx == HC_TICK && (openpete_speculative || openpete_replaying)) return HC_NOOP;
        return HC_GO;
    }
    if (ctx != HC_TICK) why = "is gameplay class: legal only from a committed tick hook";
    else if (mod_owner_posture(self)) why = "is gameplay class: refused to a mod with a runahead posture";
    else if (openpete_speculative) why = "is gameplay class: refused on a speculative tick";
    if (why) {
        OPL_DEBUG_F(mod_owner_tag(self), "%s(%s) %s", what, k->id, why);
        return HC_DENY;
    }
    return openpete_replaying ? HC_NOOP : HC_GO;
}

/** @brief Report whether a row is writable by a mod in this run: live, with a setter, and for `rewind_hold` only while rewind is on. */
static int hc_writable(const knob_desc_t *k)
{
    if (k->mut != KNOB_LIVE) return 0;
    if (k->type == KNOB_STRING ? !k->set_str : !k->set_num) return 0;
    if (!strcmp(k->id, "rewind_hold") && !openpete_rewind_enabled()) return 0;
    return 1;
}

/** @brief Report whether a numeric value is one the row takes: 0/1 for BOOL, an index for ENUM, an integral value for INT, a finite one for FLOAT, inside a declared range or the row's distinct 0 mode. */
static int hc_value_ok(const knob_desc_t *k, double v)
{
    if (!isfinite(v)) return 0;
    switch (k->type) {
    case KNOB_BOOL: return v == 0.0 || v == 1.0;
    case KNOB_ENUM: return v == floor(v) && v >= 0.0 && v < (double)k->enum_count;
    case KNOB_INT:  if (v != floor(v)) return 0; break;
    case KNOB_FLOAT: break;
    default: return 0;
    }
    if (k->num_min == 0.0f && k->num_max == 0.0f) return 1;
    if (v == 0.0 && k->zero_label) return 1;
    return v >= (double)k->num_min && v <= (double)k->num_max;
}

/* ---- ledger ------------------------------------------------------------- */

/** @brief Find a ledger entry of (mod, row); the caller holds the mutex. */
static hc_ledger_t *hc_ledger_find_locked(const char *mod, const char *row) OP_REQUIRES_CAP(s_hc_lock)
{
    for (int i = 0; i < s_ledger_n; i++)
        if (s_ledger[i].mod == mod && !strcmp(s_ledger[i].row, row)) return &s_ledger[i];
    return NULL;
}

/** @brief Record the row's value before a mod's first write to it.
 * @param mod The mod id.
 * @param k The row. */
static void hc_ledger_open(const char *mod, const knob_desc_t *k)
{
    if (k->type == KNOB_ACTION) return;
    hc_ledger_t snap = {0};
    snap.mod = mod;
    snap.row = k->id;
    snap.is_str = k->type == KNOB_STRING;
    if (snap.is_str) {
        if (k->get_str) k->get_str(k, snap.prior_str, sizeof snap.prior_str);
    } else {
        snap.prior_num = k->get_num ? k->get_num(k) : k->stored_num;
    }
    hc_lock();
    if (!hc_ledger_find_locked(mod, k->id) && s_ledger_n < HC_LEDGER_MAX)
        s_ledger[s_ledger_n++] = snap;
    hc_unlock();
}

/** @brief Report whether a row's live value equals a numeric or string value.
 * @param k The row.
 * @param is_str The value is text.
 * @param num The numeric value.
 * @param str The text. */
static int hc_row_holds(const knob_desc_t *k, int is_str, double num, const char *str)
{
    if (is_str) {
        char now[KNOB_STR_MAX] = "";
        if (k->get_str) k->get_str(k, now, sizeof now);
        return !strcmp(now, str);
    }
    const double now = k->get_num ? k->get_num(k) : k->stored_num;
    return now == num;
}

/* Save filter: documented in mod_host_control.h. */
int openpete_mods_hc_save_skips(const knob_desc_t *k)
{
    int is_str = 0, found = 0;
    double num = 0.0;
    char str[KNOB_STR_MAX] = "";
    hc_lock();
    for (int i = s_ledger_n - 1; i >= 0 && !found; i--) {
        if (strcmp(s_ledger[i].row, k->id) || !s_ledger[i].last_set) continue;
        found  = 1;
        is_str = s_ledger[i].is_str;
        num    = s_ledger[i].last_num;
        snprintf(str, sizeof str, "%s", s_ledger[i].last_str);
    }
    hc_unlock();
    return found && hc_row_holds(k, is_str, num, str);
}

/** @brief Drop every ledger entry of a row after a non-mod writer changed it; the caller holds the mutex. */
static void hc_ledger_drop_row_locked(const char *row) OP_REQUIRES_CAP(s_hc_lock)
{
    int o = 0;
    for (int i = 0; i < s_ledger_n; i++)
        if (strcmp(s_ledger[i].row, row)) s_ledger[o++] = s_ledger[i];
    s_ledger_n = o;
}

/* ---- the write observer (drain thread) -------------------------------- */

/** @brief Report whether the key path of a gameplay row raises a bug-report taint of its own, so a mod's write raises none extra. */
static int hc_row_self_taints(const char *id)
{
    static const char *const k_ids[] = { "freecam", "teleport", "state_load", "rewind_hold" };
    for (size_t i = 0; i < sizeof k_ids / sizeof k_ids[0]; i++)
        if (!strcmp(id, k_ids[i])) return 1;
    return 0;
}

/** @brief Log a mod's write the row's setter refused, once per mod and row. */
static void hc_log_refused(knob_desc_t *k, knob_writer_t w, int rc)
{
    int first = 1;
    hc_lock();
    for (int i = 0; i < s_logged_n && first; i++)
        if (s_logged[i].mod == w.mod && !strcmp(s_logged[i].row, k->id)) first = 0;
    if (first && s_logged_n < HC_LOGGED_MAX) {
        s_logged[s_logged_n].mod = w.mod;
        s_logged[s_logged_n].row = k->id;
        s_logged_n++;
    }
    hc_unlock();
    atomic_fetch_add(&s_n_refused, 1);
    if (first)
        OPL_WARN_F("mods", "host control %s: mod %s's request refused at the drain (rc %d); "
                   "later refusals of this row are not logged", k->id, w.mod ? w.mod : "?", rc);
}

/** @brief Post the row's toast for a mod's applied write, in the mod's rate-limit bucket and coalesced per row. */
static void hc_toast(const knob_desc_t *k, const char *mod)
{
    char key[OPENPETE_OSD_KEY_MAX], val[64];
    if (snprintf(key, sizeof key, "%s/hc.%s", mod, k->id) >= (int)sizeof key) return;
    if (k->type == KNOB_ACTION) snprintf(val, sizeof val, "%s", "fired");
    else knob_value_str(k, val, sizeof val);
    openpete_osd_notify(mod, key, 0, "%s: %s (%s)", k->label ? k->label : k->id, val, mod);
}

/** @brief Record a mod's applied write: the ledger's last value, the toast and the bug-report mark. */
static void hc_mod_applied(knob_desc_t *k, knob_writer_t w, double v, const char *s)
{
    atomic_fetch_add(&s_n_applied, 1);
    hc_lock();
    hc_ledger_t *e = hc_ledger_find_locked(w.mod, k->id);
    if (e) {
        e->last_set = 1;
        e->last_num = v;
        snprintf(e->last_str, sizeof e->last_str, "%s", s ? s : "");
    }
    hc_unlock();
    hc_toast(k, w.mod);
    if (hc_effect(k) == KNOB_EFFECT_GAMEPLAY && !hc_row_self_taints(k->id))
        openpete_bugrec_taint(BUGREC_TAINT_MOD_HOST_CONTROL);
}

/** @brief The registry's write observer: keeps the ledger and posts a mod write's toast.
 *
 * A write by a writer that is not a mod drops the row's entries, except on
 * a HOLD row, where that writer's hold is its own and every mod keeps its. */
static void hc_observe(knob_desc_t *k, knob_writer_t w, int rc, double v, const char *s)
{
    if (w.kind == KNOB_WRITER_RESTORE) return;
    if (w.kind == KNOB_WRITER_MOD) {
        if (rc != 0) hc_log_refused(k, w, rc);
        else hc_mod_applied(k, w, v, s);
        return;
    }
    if (rc != 0 || (k->flags & KNOB_FLAG_HOLD)) return;
    hc_lock();
    hc_ledger_drop_row_locked(k->id);
    hc_unlock();
}

/** @brief Return the canonical tick for the writer stamp. */
static unsigned hc_tick_now(void) { return openpete_canon_tick; }

/* Documented in mod_host_control.h. */
void openpete_mods_hc_init(void)
{
    knob_set_write_observer(hc_observe);
    knob_set_tick_source(hc_tick_now);
    knob_set_save_filter(openpete_mods_hc_save_skips);
    hc_lock();
    hc_refresh_locked();
    hc_unlock();
}

/* ---- restore on disable ------------------------------------------------ */

/** @brief Restore one ledger entry at the drain: release the mod's own hold on a HOLD row, else write the prior value back unless the row no longer holds the mod's last value.
 * @param e The entry, copied out of the ledger. */
static void hc_restore_entry(const hc_ledger_t *e)
{
    knob_desc_t *k = knob_registry_find(e->row);
    if (!k || !e->last_set) return;
    const int hold = (k->flags & KNOB_FLAG_HOLD) != 0;
    if (!hold && !hc_row_holds(k, e->is_str, e->last_num, e->last_str)) return;
    const knob_writer_t w = { KNOB_WRITER_RESTORE, e->mod };
    int rc;
    if (e->is_str) rc = knob_write_str(k, e->prior_str, w);
    else rc = knob_write_num(k, hold ? 0.0 : e->prior_num, w);
    atomic_fetch_add(&s_n_restored, 1);
    OPL_INFO_F("mods", "host control %s restored for disabled mod %s (rc %d)", k->id, e->mod, rc);
}

/** @brief Report whether the entry's row is `pause` while the bug-report tester note is open, which defers its restore. */
static int hc_restore_waits(const hc_ledger_t *e)
{
    return !strcmp(e->row, "pause") && openpete_bugreport_note_open();
}

/** @brief The queued restore of a disabled mod's rows, run at the drain after the requests its toggle-off hook made.
 *
 * A row another writer changed since is left alone; when a later mod's
 * entry exists on that row, it inherits this mod's prior value. A `pause`
 * entry while the tester note is open is queued again for the next drain.
 * @param arg The mod id pointer.
 * @param w Unused. */
static void hc_restore_call(const void *arg, knob_writer_t w)
{
    (void)w;
    const char *mod;
    memcpy(&mod, arg, sizeof mod);
    hc_ledger_t *mine = malloc(sizeof *mine * HC_LEDGER_MAX);
    if (!mine) return;
    int n = 0, waits = 0;
    hc_lock();
    int o = 0;
    for (int i = 0; i < s_ledger_n; i++) {
        if (s_ledger[i].mod != mod) { s_ledger[o++] = s_ledger[i]; continue; }
        if (hc_restore_waits(&s_ledger[i])) { s_ledger[o++] = s_ledger[i]; waits = 1; continue; }
        mine[n++] = s_ledger[i];
    }
    s_ledger_n = o;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < s_ledger_n; j++)
            if (!strcmp(s_ledger[j].row, mine[i].row)) {
                s_ledger[j].prior_num = mine[i].prior_num;
                snprintf(s_ledger[j].prior_str, sizeof s_ledger[j].prior_str, "%s",
                         mine[i].prior_str);
            }
    hc_unlock();
    for (int i = 0; i < n; i++) hc_restore_entry(&mine[i]);
    free(mine);
    if (waits) (void)knob_request_call(hc_restore_call, &mod, sizeof mod,
                                       knob_writer(KNOB_WRITER_RESTORE));
}

/* Documented in mod_host_control.h. */
void openpete_mods_hc_on_disable(openpete_mod_t *mod)
{
    const char *id = mod_owner_id(mod);
    (void)knob_request_call(hc_restore_call, &id, sizeof id, knob_writer(KNOB_WRITER_RESTORE));
}

/* ---- host hooks --------------------------------------------------------- */

/* Documented in mod_host_control.h. */
void openpete_mods_hc_remove_owner(openpete_mod_t *mod)
{
    hc_lock();
    hc_mod_t *m = hc_mod_locked(mod);
    if (m) m->host_fn = NULL;
    hc_unlock();
}

/* Documented in mod_host_control.h. */
void openpete_mods_host_hooks_run(void) OP_REQUIRES(sim)
{
    openpete_mod_t      *mods[HC_MODS_MAX];
    openpete_mod_host_fn fns[HC_MODS_MAX];
    int n = 0;
    hc_lock();
    for (int i = 0; i < s_mod_n; i++)
        if (s_mods[i].host_fn) {
            mods[n]  = s_mods[i].mod;
            fns[n++] = s_mods[i].host_fn;
        }
    hc_unlock();
    for (int i = 0; i < n; i++) {
        if (!mod_owner_enabled(mods[i]) || mod_owner_closed(mods[i])) continue;
        const openpete_mods_site_t site = openpete_mods_site_open(OPENPETE_MODS_CTX_HOST);
        fns[i](mods[i]);
        openpete_mods_site_close(site);
        atomic_fetch_add(&s_n_host_runs, 1);
    }
}

/* ---- api entries -------------------------------------------------------- */

/* Documented at openpete_mod_api::register_host_hook. */
int openpete_mods_hc_register_host_hook(openpete_mod_t *self, openpete_mod_host_fn fn)
{
    if (!self || hc_ctx() != HC_TICK) {
        OPL_ERROR_F(self ? mod_owner_tag(self) : "mods",
                    "register_host_hook refused: legal from entry and tick context only");
        return -1;
    }
    hc_lock();
    hc_mod_t *m = hc_mod_locked(self);
    if (m) m->host_fn = fn;
    hc_unlock();
    return m ? 0 : -1;
}

/* Documented at openpete_mod_api::host_control_count. */
int openpete_mods_hc_count(openpete_mod_t *self)
{
    (void)self;
    if (hc_ctx() == HC_REFUSE) return -1;
    hc_lock();
    hc_refresh_locked();
    const int n = s_id_n;
    hc_unlock();
    return n;
}

/** @brief Map a registry row type to its OPENPETE_MOD_HC_* value. */
static uint32_t hc_type(const knob_desc_t *k)
{
    switch (k->type) {
    case KNOB_BOOL:   return OPENPETE_MOD_HC_BOOL;
    case KNOB_INT:    return OPENPETE_MOD_HC_INT;
    case KNOB_FLOAT:  return OPENPETE_MOD_HC_FLOAT;
    case KNOB_ENUM:   return OPENPETE_MOD_HC_ENUM;
    case KNOB_STRING: return OPENPETE_MOD_HC_STRING;
    default:          return OPENPETE_MOD_HC_ACTION;
    }
}

/** @brief Return a row's OPENPETE_MOD_HC_* flags as they hold now. */
static uint32_t hc_flags(const knob_desc_t *k)
{
    uint32_t f = 0;
    if (hc_writable(k)) f |= OPENPETE_MOD_HC_WRITABLE;
    if (k->flags & KNOB_FLAG_HOLD) f |= OPENPETE_MOD_HC_HOLD;
    if (hc_effect(k) == KNOB_EFFECT_PRESENTATION) f |= OPENPETE_MOD_HC_PRESENTATION;
    if (k->effect == KNOB_EFFECT_PACE) f |= OPENPETE_MOD_HC_PACE;
    if (!k->visible || k->visible(k)) f |= OPENPETE_MOD_HC_VISIBLE;
    return f;
}

/** @brief Return the tokens a row offers: an ENUM row's entries, a STRING row's vocabulary, else 0. */
static int hc_token_count(const knob_desc_t *k)
{
    if (k->type == KNOB_ENUM || (k->type == KNOB_STRING && k->enum_values))
        return k->enum_count;
    return 0;
}

/* Documented at openpete_mod_api::host_control_info_at. */
int openpete_mods_hc_info_at(openpete_mod_t *self, int i, openpete_mod_host_control_t *out)
{
    (void)self;
    if (!out || out->struct_size != sizeof *out || hc_ctx() == HC_REFUSE) return -1;
    const knob_desc_t *k = hc_row(i);
    if (!k) return -1;
    out->id          = k->id;
    out->label       = k->label;
    out->section     = k->section;
    out->type        = hc_type(k);
    out->flags       = hc_flags(k);
    out->token_count = hc_token_count(k);
    out->num_min     = k->num_min;
    out->num_max     = k->num_max;
    return 0;
}

/* Documented at openpete_mod_api::host_control_find. */
openpete_mod_hc_t openpete_mods_hc_find(openpete_mod_t *self, const char *id)
{
    (void)self;
    if (!id || hc_ctx() == HC_REFUSE) return -1;
    const char *want = openpete_mods_hc_alias(id);
    hc_lock();
    hc_refresh_locked();
    int h = -1;
    for (int i = 0; i < s_id_n && h < 0; i++)
        if (!strcmp(s_ids[i], want)) h = i;
    hc_unlock();
    return h;
}

/** @brief Report whether a call addresses the camera lock on a game that does not serve it. */
static int hc_unserved(const knob_desc_t *k)
{
    return !strcmp(k->id, "camlock") && !hc_camlock_served();
}

/** @brief Mark a bug-report recording as host-input dependent when the read is made from tick context. */
static void hc_read_taint(void)
{
    if (hc_ctx() == HC_TICK) openpete_bugrec_taint(BUGREC_TAINT_MOD_INPUT);
}

/* Documented at openpete_mod_api::host_control_get_num. */
int openpete_mods_hc_get_num(openpete_mod_t *self, openpete_mod_hc_t h, double *out)
{
    (void)self;
    if (!out || hc_ctx() == HC_REFUSE) return -1;
    const knob_desc_t *k = hc_row(h);
    if (!k || k->type == KNOB_STRING || k->type == KNOB_ACTION) return -1;
    if (hc_unserved(k)) return OPENPETE_MOD_ERR_UNSUPPORTED;
    hc_read_taint();
    *out = k->get_num ? k->get_num(k) : k->stored_num;
    return 0;
}

/** @brief Copy text into a caller's buffer as the string entries do: at most cap - 1 bytes plus NUL, the whole length returned. */
static int hc_copy_out(const char *s, char *buf, uint32_t cap)
{
    const size_t n = strlen(s);
    if (buf && cap) snprintf(buf, cap, "%s", s);
    return (int)n;
}

/* Documented at openpete_mod_api::host_control_get_str. */
int openpete_mods_hc_get_str(openpete_mod_t *self, openpete_mod_hc_t h, char *buf, uint32_t cap)
{
    (void)self;
    if ((!buf && cap) || hc_ctx() == HC_REFUSE) return -1;
    const knob_desc_t *k = hc_row(h);
    if (!k || (k->type != KNOB_STRING && k->type != KNOB_ENUM)) return -1;
    hc_read_taint();
    if (k->type == KNOB_ENUM) {
        const int idx = (int)(k->get_num ? k->get_num(k) : k->stored_num);
        const char *tok = knob_enum_token(k, idx);
        return hc_copy_out(tok ? tok : "", buf, cap);
    }
    char now[KNOB_STR_MAX] = "";
    if (k->get_str) k->get_str(k, now, sizeof now);
    return hc_copy_out(now, buf, cap);
}

/** @brief Open the ledger entry for a mod's first write and queue the value write.
 * @return 0 when queued, -1 when the queue refused it. */
static int hc_queue_num(openpete_mod_t *self, const knob_desc_t *k, double v)
{
    const char *mod = mod_owner_id(self);
    hc_ledger_open(mod, k);
    const knob_writer_t w = { KNOB_WRITER_MOD, mod };
    const int rc = knob_request_num(k, v, w);
    if (rc == 0) atomic_fetch_add(&s_n_queued, 1);
    return rc;
}

/** @brief Run the checks every write and fire shares: a known, served, writable row of an accepted type.
 * @return 0 to continue, -1 or OPENPETE_MOD_ERR_UNSUPPORTED to return. */
static int hc_write_precheck(const knob_desc_t *k, int want_action)
{
    if (!k) return -1;
    if (hc_unserved(k)) return OPENPETE_MOD_ERR_UNSUPPORTED;
    if ((k->type == KNOB_ACTION) != want_action) return -1;
    return hc_writable(k) ? 0 : -1;
}

/** @brief Refuse a `pause` write while the bug-report tester note is open, whose own pause and resume share the pause state. */
static int hc_pause_blocked(const knob_desc_t *k)
{
    return !strcmp(k->id, "pause") && openpete_bugreport_note_open();
}

/* Documented at openpete_mod_api::host_control_set_num. */
int openpete_mods_hc_set_num(openpete_mod_t *self, openpete_mod_hc_t h, double v)
{
    const knob_desc_t *k = hc_row(h);
    const int pre = hc_write_precheck(k, 0);
    if (pre) return pre;
    if (k->type == KNOB_STRING || !hc_value_ok(k, v) || hc_pause_blocked(k)) return -1;
    const hc_verdict_t vd = hc_write_verdict(self, k, "host_control_set_num");
    if (vd != HC_GO) return vd == HC_NOOP ? 0 : -1;
    return hc_queue_num(self, k, v);
}

/** @brief Report whether every comma-separated item of a STRING value is a token of the row's vocabulary, or the value is empty or "none". */
static int hc_vocab_ok(const knob_desc_t *k, const char *v)
{
    if (!k->enum_values || !*v || !strcmp(v, "none")) return 1;
    char buf[KNOB_STR_MAX];
    snprintf(buf, sizeof buf, "%s", v);
    for (char *save = NULL, *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        int hit = 0;
        for (int i = 0; i < k->enum_count && !hit; i++) hit = !strcmp(tok, k->enum_values[i]);
        if (!hit) return 0;
    }
    return 1;
}

/** @brief Return the index of an ENUM row's token, or -1. */
static int hc_token_index(const knob_desc_t *k, const char *v)
{
    for (int i = 0; i < k->enum_count; i++) {
        const char *t = knob_enum_token(k, i);
        if (t && !strcmp(t, v)) return i;
    }
    return -1;
}

/* Documented at openpete_mod_api::host_control_set_str. */
int openpete_mods_hc_set_str(openpete_mod_t *self, openpete_mod_hc_t h, const char *v)
{
    const knob_desc_t *k = hc_row(h);
    const int pre = hc_write_precheck(k, 0);
    if (pre) return pre;
    if (!v || (k->type != KNOB_STRING && k->type != KNOB_ENUM) || strlen(v) >= KNOB_STR_MAX)
        return -1;
    const int idx = k->type == KNOB_ENUM ? hc_token_index(k, v) : 0;
    if (idx < 0 || (k->type == KNOB_STRING && !hc_vocab_ok(k, v))) return -1;
    const hc_verdict_t vd = hc_write_verdict(self, k, "host_control_set_str");
    if (vd != HC_GO) return vd == HC_NOOP ? 0 : -1;
    if (k->type == KNOB_ENUM) return hc_queue_num(self, k, idx);
    const char *mod = mod_owner_id(self);
    hc_ledger_open(mod, k);
    const knob_writer_t w = { KNOB_WRITER_MOD, mod };
    const int rc = knob_request_str(k, v, w);
    if (rc == 0) atomic_fetch_add(&s_n_queued, 1);
    return rc;
}

/** @brief Report the ACTION gate: a row without a gate can always run, else its getter's verdict. */
static int hc_action_ready(const knob_desc_t *k)
{
    return !k->get_num || k->get_num(k) != 0.0;
}

/** @brief Refuse a second firing of one gameplay row within one canonical tick, and a screenshot while one is pending. */
static int hc_fire_blocked(openpete_mod_hc_t h, const knob_desc_t *k)
{
    if (!strcmp(k->id, "screenshot")) return openpete_screenshot_pending();
    if (hc_effect(k) != KNOB_EFFECT_GAMEPLAY) return 0;
    const unsigned stamp = openpete_canon_tick + 1u;
    hc_lock();
    const int dup = s_fire_tick[h] == stamp;
    s_fire_tick[h] = stamp;
    hc_unlock();
    return dup;
}

/* Documented at openpete_mod_api::host_control_fire. */
int openpete_mods_hc_fire(openpete_mod_t *self, openpete_mod_hc_t h)
{
    const knob_desc_t *k = hc_row(h);
    const int pre = hc_write_precheck(k, 1);
    if (pre) return pre;
    const hc_verdict_t vd = hc_write_verdict(self, k, "host_control_fire");
    if (vd != HC_GO) return vd == HC_NOOP ? 0 : -1;
    if (hc_fire_blocked(h, k)) return -1;
    if (!strcmp(k->id, "quit"))
        OPL_INFO_F("mods", "quit requested by mod %s", mod_owner_id(self));
    return hc_queue_num(self, k, 1.0);
}

/* Documented at openpete_mod_api::host_control_ready. */
int openpete_mods_hc_ready(openpete_mod_t *self, openpete_mod_hc_t h)
{
    (void)self;
    if (hc_ctx() == HC_REFUSE) return -1;
    const knob_desc_t *k = hc_row(h);
    if (!k || k->type != KNOB_ACTION) return -1;
    hc_read_taint();
    return hc_action_ready(k) ? 1 : 0;
}

/* Documented at openpete_mod_api::host_control_token. */
int openpete_mods_hc_token(openpete_mod_t *self, openpete_mod_hc_t h, int i, char *buf, uint32_t cap)
{
    (void)self;
    if ((!buf && cap) || hc_ctx() == HC_REFUSE) return -1;
    const knob_desc_t *k = hc_row(h);
    if (!k || i < 0 || i >= hc_token_count(k)) return -1;
    const char *t = k->type == KNOB_ENUM ? knob_enum_token(k, i) : k->enum_values[i];
    return t ? hc_copy_out(t, buf, cap) : -1;
}

/* ---- camera poses ------------------------------------------------------- */

#define HC_POSE_ALL (OPENPETE_MOD_POSE_POS | OPENPETE_MOD_POSE_YAW | \
                     OPENPETE_MOD_POSE_PITCH | OPENPETE_MOD_POSE_ROLL)

/** @brief Validate a pose argument: size, a non-empty mask of known bits, finite present fields. */
static int hc_pose_ok(const openpete_mod_cam_pose_t *p)
{
    if (!p || p->struct_size != sizeof *p || !p->present || (p->present & ~HC_POSE_ALL)) return 0;
    const double v[6] = { p->x, p->y, p->z, p->yaw, p->pitch, p->roll };
    for (int i = 0; i < 6; i++)
        if (!isfinite(v[i])) return 0;
    return 1;
}

/** @brief Fill a pose struct from a camera's six values and its field mask. */
static void hc_pose_fill(openpete_mod_cam_pose_t *out, const double v[6], uint32_t present)
{
    out->present = present;
    out->x = v[0]; out->y = v[1]; out->z = v[2];
    out->yaw = v[3]; out->pitch = v[4]; out->roll = v[5];
}

/* Documented at openpete_mod_api::camlock_pose_get. */
int openpete_mods_hc_camlock_pose_get(openpete_mod_t *self, openpete_mod_cam_pose_t *out)
{
    (void)self;
    if (!out || out->struct_size != sizeof *out || hc_ctx() == HC_REFUSE) return -1;
    if (!hc_camlock_served()) return OPENPETE_MOD_ERR_UNSUPPORTED;
    double v[6] = {0};
    if (!openpete_camlock_published_pose(v)) return -1;
    hc_pose_fill(out, v, OPENPETE_MOD_POSE_POS | OPENPETE_MOD_POSE_YAW | OPENPETE_MOD_POSE_PITCH);
    return 0;
}

/* Documented at openpete_mod_api::camlock_pose_set. */
int openpete_mods_hc_camlock_pose_set(openpete_mod_t *self, const openpete_mod_cam_pose_t *p)
{
    const hc_ctx_t ctx = hc_ctx();
    if (ctx == HC_REFUSE || !hc_pose_ok(p)) return -1;
    if (!hc_camlock_served()) return OPENPETE_MOD_ERR_UNSUPPORTED;
    if ((p->present & OPENPETE_MOD_POSE_ROLL) && p->roll != 0.0) return -1;
    if (!mod_owner_enabled(self) && openpete_mods_site_now().ctx != OPENPETE_MODS_CTX_TOGGLE)
        return -1;
    if (ctx == HC_TICK && (openpete_speculative || openpete_replaying)) return 0;
    hc_note_pure(self);
    const double v[6] = { p->x, p->y, p->z, p->yaw, p->pitch, 0.0 };
    openpete_camlock_mailbox_set(p->present & ~OPENPETE_MOD_POSE_ROLL, v);
    return 0;
}

/* Documented at openpete_mod_api::freecam_pose_get. */
int openpete_mods_hc_freecam_pose_get(openpete_mod_t *self, CPUState *cpu,
                                      openpete_mod_cam_pose_t *out)
{
    (void)self;
    const hc_ctx_t ctx = hc_ctx();
    if (!out || out->struct_size != sizeof *out || ctx == HC_REFUSE) return -1;
    double v[6];
    const int got = cpu && ctx == HC_TICK ? openpete_freecam_tick_pose(v)
                                          : openpete_freecam_published_pose(v);
    if (!openpete_freecam_active() || !got) return -1;
    hc_pose_fill(out, v, HC_POSE_ALL);
    return 0;
}

/* A freecam pose request as the queue carries it. */
typedef struct {
    uint32_t present;
    double   v[6];
    const char *mod;
} hc_pose_req_t;

/** @brief Apply a mod's queued free-camera pose at the drain: engage through the free-camera key's path when disengaged, and leave the pose in the slot the drive stamps. */
static void hc_freecam_pose_call(const void *arg, knob_writer_t w)
{
    (void)w;
    hc_pose_req_t r;
    memcpy(&r, arg, sizeof r);
    knob_desc_t *k = knob_registry_find("freecam");
    if (!openpete_freecam_active() && openpete_freecam_pending_active() != 1) {
        if (k) hc_ledger_open(r.mod, k);
        openpete_freecam_request_active(true);
        hc_lock();
        hc_ledger_t *e = k ? hc_ledger_find_locked(r.mod, "freecam") : NULL;
        if (e) { e->last_set = 1; e->last_num = 1.0; }
        hc_unlock();
    }
    openpete_freecam_pose_request(r.present, r.v);
    atomic_fetch_add(&s_n_applied, 1);
}

/* Documented at openpete_mod_api::freecam_pose_set. */
int openpete_mods_hc_freecam_pose_set(openpete_mod_t *self, const openpete_mod_cam_pose_t *p)
{
    if (!hc_pose_ok(p)) return -1;
    const knob_desc_t *k = knob_registry_find("freecam");
    if (!k) return -1;
    const hc_verdict_t vd = hc_write_verdict(self, k, "freecam_pose_set");
    if (vd != HC_GO) return vd == HC_NOOP ? 0 : -1;
    hc_pose_req_t r;
    memset(&r, 0, sizeof r);
    r.present = p->present;
    r.v[0] = p->x; r.v[1] = p->y; r.v[2] = p->z;
    r.v[3] = p->yaw; r.v[4] = p->pitch; r.v[5] = p->roll;
    r.mod = mod_owner_id(self);
    const knob_writer_t w = { KNOB_WRITER_MOD, r.mod };
    const int rc = knob_request_call(hc_freecam_pose_call, &r, sizeof r, w);
    if (rc == 0) atomic_fetch_add(&s_n_queued, 1);
    return rc;
}

/* ---- aliases and report ------------------------------------------------- */

/* Documented in mod_host_control.h. */
const char *openpete_mods_hc_alias(const char *id)
{
    /* Retired id -> its replacement. Append only: a row rename lands here. */
    static const char *const k_alias[][2] = {
        { NULL, NULL },
    };
    for (size_t i = 0; k_alias[i][0]; i++)
        if (!strcmp(id, k_alias[i][0])) return k_alias[i][1];
    return id;
}

/* Documented in mod_host_control.h. */
void openpete_mods_hc_report(void)
{
    if (!atomic_load(&s_n_queued) && !atomic_load(&s_n_host_runs)) return;
    hc_lock();
    const int handles = s_id_n;
    hc_unlock();
    OPL_INFO_F("mods", "host controls: handles=%d queued=%llu applied=%llu refused=%llu "
               "restored=%llu host_runs=%llu", handles,
               (unsigned long long)atomic_load(&s_n_queued),
               (unsigned long long)atomic_load(&s_n_applied),
               (unsigned long long)atomic_load(&s_n_refused),
               (unsigned long long)atomic_load(&s_n_restored),
               (unsigned long long)atomic_load(&s_n_host_runs));
}
