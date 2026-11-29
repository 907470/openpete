// hostctl-probe - CI fixture for the api 13 host-control entries (see
// mod.toml). Walks the rows of its class one at a time: writes a value
// distinct from the current one (alternately from the tick hook and from
// the host hook), reads it back three ticks later, writes the original
// back, and logs one hc-rb line per row; ACTION rows have their ready gate
// read. Mode 4 runs in two copies that hold and release turbo and
// rewind_hold on one schedule. The shutdown hook logs the summary line the
// harness parses.

#include <openpete_mod_api.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#define MAX_ROWS 640

static const openpete_mod_api_t* g_api;
static openpete_mod_t*           g_self;
static int      g_mode;               /* 1 fx, 2 gameplay, 3 matrix, 4 holds */
static unsigned g_start, g_pause_at, g_rewind, g_hold_at;
static int      g_role;               /* mode 4: 1 or 2 */

static unsigned s_tick;               /* tick-hook calls */
static int      s_rows[MAX_ROWS];     /* handles under test */
static int      s_nrows;
static int      s_cur = -1;           /* index into s_rows */
static int      s_phase;              /* 0 write due, 1 written, 2 restored */
static unsigned s_at;                 /* tick of the last phase change */
static int      s_host_write;         /* the host hook makes the pending write */
static double   s_orig, s_want;
static char     s_orig_s[256], s_want_s[256];
static int      s_is_str;

static int s_changed, s_failed, s_skipped, s_gp_refused, s_gp_accepted, s_ready;
static unsigned s_host_runs;
static int s_steps_left = -1, s_steps_fired;
static unsigned s_pause_seen, s_resumed_at;
static int s_host_probed, s_rewind_done, s_fc_state, s_dup_ok;
static unsigned s_live_ticks;        /* consecutive tick-hook calls with gameplay live */
static int h_pause, h_step, h_slot, h_teleport, h_rewind_hold, h_freecam, h_fov, h_turbo;
static int s_hold_stage;              /* mode 4: rewind hold 0 waiting, 1 written, 2 run out, 3 turbo held */
static double s_turbo_last = -1.0;    /* mode 4: the turbo value read at the last tick */

/** @brief Report whether a row id is left out of the walk, with the reason in the comment. */
static int skipped_id(const char* id) {
    static const char* const k_skip[] = {
        "log_level", "log_format",          /* the harness parses the log */
        "fullscreen", "vsync", "perf_stats", /* window, swapchain, overlay: no headless consumer */
        "osd_anchor", "fps_anchor", "record_fps_overlay",
        "pause", "frame_step",               /* driven by their own case; out of the matrix schedule */
        "quit", "state_load", "state_save",  /* end or replace the run */
        "warp_level", "warp_area", "custom_level", "custom_level_mode", /* follow rows */
        "rewind_hold", "freecam", "bug_report", "rewind",
        "fillpick_preview",                  /* reads 1 only while the fill-tag inspector is engaged */
        "notex", "wireframe",                /* the getter reads the flag a windowed present applied */
    };
    for (size_t i = 0; i < sizeof k_skip / sizeof k_skip[0]; i++)
        if (!strcmp(id, k_skip[i])) return 1;
    /* The matrix schedule leaves runahead off: while it is armed a
     * presentation write from a speculative tick hook is a no-op, and the
     * gameplay hash log records no row for the ticks the arm commits in
     * one iteration, so the cell could not compare them. */
    return g_mode == 3 && !strcmp(id, "runahead");
}

/** @brief Report whether a row's class is the one this mode walks. */
static int class_wanted(uint32_t flags) {
    const int fx = (flags & (OPENPETE_MOD_HC_PRESENTATION | OPENPETE_MOD_HC_PACE)) != 0;
    return g_mode == 2 ? !fx : fx;
}

/** @brief Build the walk list and log one hc-row line per control. */
static void enumerate(void) {
    const int n = g_api->host_control_count(g_self);
    for (int h = 0; h < n && s_nrows < MAX_ROWS; h++) {
        openpete_mod_host_control_t c = { .struct_size = sizeof c };
        if (g_api->host_control_info_at(g_self, h, &c) != 0) continue;
        g_api->log(g_self, OP_MOD_LOG_DEBUG, "hc-row %s type=%u flags=0x%x tokens=%d",
                   c.id, c.type, c.flags, c.token_count);
        if (c.type == OPENPETE_MOD_HC_ACTION) {
            if (g_api->host_control_ready(g_self, h) >= 0) s_ready++;
            continue;
        }
        if (!(c.flags & OPENPETE_MOD_HC_WRITABLE) || !class_wanted(c.flags) || skipped_id(c.id))
            continue;
        s_rows[s_nrows++] = h;
    }
    g_api->log(g_self, OP_MOD_LOG_INFO, "hostctl-probe: %d controls, %d in the walk, %d ready reads",
               n, s_nrows, s_ready);
}

/** @brief Choose a value distinct from the current one for a numeric row. */
static double other_num(const openpete_mod_host_control_t* c, double cur) {
    if (c->type == OPENPETE_MOD_HC_BOOL) return cur != 0.0 ? 0.0 : 1.0;
    if (c->num_min == 0.0f && c->num_max == 0.0f) return cur + 1.0;
    if (cur != (double)c->num_max) return c->type == OPENPETE_MOD_HC_INT ? floor(c->num_max) : c->num_max;
    return c->type == OPENPETE_MOD_HC_INT ? ceil(c->num_min) : c->num_min;
}

/** @brief Read the current value of the row under test into a number or a token. */
static int read_cur(int h, const openpete_mod_host_control_t* c, double* num, char* s) {
    if (c->type == OPENPETE_MOD_HC_ENUM || c->type == OPENPETE_MOD_HC_STRING)
        return g_api->host_control_get_str(g_self, h, s, 256) >= 0 ? 0 : -1;
    return g_api->host_control_get_num(g_self, h, num);
}

/** @brief Pick the target value of the row under test; 0 when the row has nothing to change to. */
static int pick_target(int h, const openpete_mod_host_control_t* c) {
    s_is_str = c->type == OPENPETE_MOD_HC_ENUM || c->type == OPENPETE_MOD_HC_STRING;
    if (read_cur(h, c, &s_orig, s_orig_s) != 0) return 0;
    if (!s_is_str) { s_want = other_num(c, s_orig); return 1; }
    for (int i = 0; i < c->token_count; i++) {
        char t[256];
        if (g_api->host_control_token(g_self, h, i, t, sizeof t) < 0) continue;
        if (strcmp(t, s_orig_s)) { snprintf(s_want_s, sizeof s_want_s, "%s", t); return 1; }
    }
    return 0;
}

/** @brief Write the target (or, restoring, the original) of the row under test. */
static int write_row(int restore) {
    const int h = s_rows[s_cur];
    if (s_is_str) return g_api->host_control_set_str(g_self, h, restore ? s_orig_s : s_want_s);
    return g_api->host_control_set_num(g_self, h, restore ? s_orig : s_want);
}

/** @brief Compare the row's applied value with the target and log the verdict. */
static void check_row(void) {
    const int h = s_rows[s_cur];
    openpete_mod_host_control_t c = { .struct_size = sizeof c };
    g_api->host_control_info_at(g_self, h, &c);
    double now = 0.0;
    char now_s[256] = "";
    int ok = read_cur(h, &c, &now, now_s) == 0;
    if (ok) ok = s_is_str ? !strcmp(now_s, s_want_s)
                          : fabs(now - s_want) <= 1e-3 * (fabs(s_want) > 1.0 ? fabs(s_want) : 1.0);
    if (ok) s_changed++; else s_failed++;
    if (s_is_str)
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc-rb %s %s from=%s want=%s now=%s (%s)", c.id,
                   ok ? "ok" : "FAIL", s_orig_s, s_want_s, now_s, s_host_write ? "host" : "tick");
    else
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc-rb %s %s from=%g want=%g now=%g (%s)", c.id,
                   ok ? "ok" : "FAIL", s_orig, s_want, now, s_host_write ? "host" : "tick");
}

/** @brief Advance the walk one step: write, check and restore, a few ticks apart. */
static void walk_step(int from_host) {
    if (s_cur >= s_nrows) {
        if (g_mode != 3 || !s_nrows) return;
        s_cur = 0;                      /* the matrix schedule cycles */
    }
    if (s_cur < 0) { s_cur = 0; s_phase = 0; }
    if (s_phase == 0) {
        if (from_host != s_host_write) return;
        openpete_mod_host_control_t c = { .struct_size = sizeof c };
        g_api->host_control_info_at(g_self, s_rows[s_cur], &c);
        const int rc = pick_target(s_rows[s_cur], &c) ? write_row(0) : 1;
        if (rc != 0) {
            s_skipped++;
            if (rc == OPENPETE_MOD_ERR_UNSUPPORTED)
                g_api->log(g_self, OP_MOD_LOG_INFO, "hc-rb %s unserved (this game has no such control)", c.id);
            else
                g_api->log(g_self, OP_MOD_LOG_INFO, "hc-rb %s skipped (no other value or refused)", c.id);
            s_cur++;
            s_host_write = g_mode != 2 && (s_cur & 1) == 0;
            return;
        }
        s_phase = 1; s_at = s_tick;
    } else if (!from_host && s_phase == 1 && s_tick >= s_at + 3) {
        check_row();
        /* A presentation or pace write from a tick hook is a no-op on a
         * speculative tick (it still returns 0), so a restore made there can
         * leave a row such as runahead at its probe value for the rest of the
         * run. Modes 1 and 3 restore from the host hook, whose writes always
         * apply; mode 2's gameplay rows restore from the tick hook. */
        if (g_mode == 2) { (void)write_row(1); s_phase = 2; s_at = s_tick; }
        else s_phase = 3;
    } else if (from_host && s_phase == 3) {
        (void)write_row(1);
        s_phase = 2; s_at = s_tick;
    } else if (!from_host && s_phase == 2 && s_tick >= s_at + 2) {
        s_cur++;
        s_phase = 0;
        s_host_write = g_mode != 2 && (s_cur & 1) == 0;
    }
}

/** @brief Mode 1 and 3: every tick, a gameplay write from the tick hook must return -1 for this posture-declaring mod. */
static void gameplay_probe(void) {
    double v = 0.0;
    if (h_slot < 0 || g_api->host_control_get_num(g_self, h_slot, &v) != 0) return;
    if (g_api->host_control_set_num(g_self, h_slot, v) == -1) s_gp_refused++;
    else s_gp_accepted++;
}

/** @brief Mode 2: a second gameplay firing within one tick is refused; after the walk, hold the rewind once, then engage and place the free camera. */
static void gameplay_cases(CPUState* cpu) {
    if (!s_dup_ok && h_teleport >= 0) {
        const int a = g_api->host_control_fire(g_self, h_teleport);
        const int b = g_api->host_control_fire(g_self, h_teleport);
        s_dup_ok = 1;
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc: teleport fire twice in one tick rc=%d,%d", a, b);
    }
    openpete_mod_cam_pose_t p = { .struct_size = sizeof p };
    s_live_ticks = g_api->gameplay_live(g_self, cpu) ? s_live_ticks + 1u : 0u;
    if (g_rewind && !s_rewind_done) {
        /* Keyframes are taken during live play only: wait until they span
         * more than the hold. */
        if (s_cur < s_nrows || s_live_ticks < 4u * g_rewind + 120u) return;
        const int rc = g_api->host_control_set_num(g_self, h_rewind_hold, (double)g_rewind);
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc: rewind_hold %u rc=%d tick=%u", g_rewind, rc, s_tick);
        s_rewind_done = 1;
        return;
    }
    /* Each seek of the hold replays ticks, and a request from a
     * rewind-replay tick is a no-op: wait until the hold has run out. */
    double hold = 0.0;
    if (g_rewind && (g_api->host_control_get_num(g_self, h_rewind_hold, &hold) != 0 || hold != 0.0)) {
        s_at = s_tick;
        return;
    }
    if (s_fc_state == 0 && s_tick >= s_at + 30u && g_api->gameplay_live(g_self, cpu)) {
        p.present = OPENPETE_MOD_POSE_POS | OPENPETE_MOD_POSE_YAW;
        p.x = 30000.0; p.y = 40000.0; p.z = 6000.0; p.yaw = 1024.0;
        const int rc = g_api->freecam_pose_set(g_self, &p);
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc: freecam_pose_set rc=%d tick=%u", rc, s_tick);
        if (rc == 0) { s_fc_state = 1; s_at = s_tick; }
    } else if (s_fc_state == 1 && s_tick >= s_at + 4) {
        const int rc = g_api->freecam_pose_get(g_self, cpu, &p);
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc: freecam_pose_get rc=%d pos=(%.0f, %.0f, %.0f) yaw=%.0f",
                   rc, p.x, p.y, p.z, p.yaw);
        if (h_freecam >= 0) (void)g_api->host_control_set_num(g_self, h_freecam, 0.0);
        s_fc_state = 2;
    }
}

/** @brief Mode 4: read a row's live value, -1 when the read is refused. */
static double hold_read(int h) {
    double v = -1.0;
    if (h < 0 || g_api->host_control_get_num(g_self, h, &v) != 0) return -1.0;
    return v;
}

/** @brief Mode 4: write a row and log the write with the value read before it. */
static int hold_write(const char* id, int h, double v) {
    const int rc = g_api->host_control_set_num(g_self, h, v);
    g_api->log(g_self, OP_MOD_LOG_INFO, "hc: holds role=%d tick=%u %s %g rc=%d", g_role,
               s_tick, id, v, rc);
    return rc;
}

/** @brief Mode 4, offset 0-25: two copies hold and release turbo in turn; each read logs the value one copy sees after the other's write. */
static void holds_turbo_steps(unsigned t) {
    if (t == 0 && g_role == 1) {
        openpete_mod_host_control_t c = { .struct_size = sizeof c };
        if (h_rewind_hold >= 0 && g_api->host_control_info_at(g_self, h_rewind_hold, &c) == 0)
            g_api->log(g_self, OP_MOD_LOG_INFO, "hc: holds rewind_hold range %g..%g", c.num_min, c.num_max);
        const int over = g_api->host_control_set_num(g_self, h_rewind_hold, (double)c.num_max + 1.0);
        (void)g_api->host_control_set_num(g_self, h_rewind_hold, 0.0);
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc: holds rewind_hold over the range rc=%d", over);
    }
    if ((t == 0 && g_role == 1) || (t == 10 && g_role == 2)) hold_write("turbo", h_turbo, 1.0);
    if ((t == 5 && g_role == 2) || (t == 15 && g_role == 1)) hold_write("turbo", h_turbo, 0.0);
    if ((t == 10 && g_role == 1) || (t == 20 && g_role == 2) || (t == 25 && g_role == 1))
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc: holds role=%d read t=%u turbo=%g", g_role, t,
                   hold_read(h_turbo));
    if (t == 20 && g_role == 2) hold_write("turbo", h_turbo, 0.0);
}

/** @brief Mode 4: the turbo steps, then once keyframes span the hold both copies hold the rewind in one tick (role 2, whose override runs first, for g_rewind ticks; role 1 for a quarter of it), then both hold turbo for the disable case. */
static void holds_cases(CPUState* cpu) {
    const unsigned t = s_tick - g_start;
    s_live_ticks = g_api->gameplay_live(g_self, cpu) ? s_live_ticks + 1u : 0u;
    s_turbo_last = hold_read(h_turbo);
    if (t <= 25u) { holds_turbo_steps(t); return; }
    if (s_hold_stage == 0 && g_rewind && s_live_ticks >= 4u * g_rewind + 120u) {
        hold_write("rewind_hold", h_rewind_hold, g_role == 2 ? (double)g_rewind : (double)(g_rewind / 4u));
        s_hold_stage = 1;
    } else if (s_hold_stage == 1 && hold_read(h_rewind_hold) == 0.0) {
        s_hold_stage = 2;
        s_at = s_tick;
    } else if (s_hold_stage == 2 && s_tick >= s_at + 10u) {
        hold_write("turbo", h_turbo, 1.0);
        s_hold_stage = 3;
    }
}

/** @brief Tick hook (GamestateDraw on Spyro 1, the camera clock on Spyro 2 and 3): count the tick, run the schedule, continue the chain. */
static void on_tick(CPUState* cpu) {
    s_tick++;
    if (s_tick == g_pause_at && g_mode == 1 && h_pause >= 0) {
        const int rc = g_api->host_control_set_num(g_self, h_pause, 1.0);
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc: pause set tick=%u rc=%d", s_tick, rc);
        s_steps_left = 3;
    }
    if (s_tick == g_hold_at && h_fov >= 0) {
        double before = -1.0;
        (void)g_api->host_control_get_num(g_self, h_fov, &before);
        const int rc = g_api->host_control_set_num(g_self, h_fov, 90.0);
        g_api->log(g_self, OP_MOD_LOG_INFO, "hc: fov hold 90 tick=%u rc=%d before=%g", s_tick, rc, before);
    }
    if (s_tick >= g_start && g_mode == 4) {
        holds_cases(cpu);
    } else if (s_tick >= g_start) {
        if (g_mode == 2) gameplay_cases(cpu);
        else gameplay_probe();
        walk_step(0);
    }
    g_api->base(cpu);
}

/** @brief Host hook, once per host-loop iteration: one-time refusal probes, the host-side writes of the walk, and the pause-step-resume case. */
static void on_host(openpete_mod_t* self) {
    s_host_runs++;
    if (!s_host_probed && s_tick >= g_start) {
        s_host_probed = 1;
        const int b = g_api->bus_call(self, NULL, "hostctl/1", 0, 0);
        const void* gp = g_api->guest(0x80010000u);
        double v = 0.0;
        int gw = -9;
        if (h_slot >= 0 && g_api->host_control_get_num(self, h_slot, &v) == 0)
            gw = g_api->host_control_set_num(self, h_slot, v);
        g_api->log(self, OP_MOD_LOG_INFO, "hc: host hook bus_call rc=%d guest=%s gameplay set rc=%d",
                   b, gp ? "ptr" : "NULL", gw);
    }
    if (s_tick >= g_start && g_mode != 4) walk_step(1);
    if (s_steps_left < 0) return;
    double paused = 0.0;
    if (g_api->host_control_get_num(self, h_pause, &paused) != 0 || paused == 0.0) return;
    if (!s_pause_seen) {
        s_pause_seen = s_tick;
        g_api->log(self, OP_MOD_LOG_INFO, "hc: paused seen tick=%u", s_tick);
    }
    if (s_steps_left > 0) {
        if (g_api->host_control_ready(self, h_step) == 1 &&
            g_api->host_control_fire(self, h_step) == 0) {
            s_steps_left--;
            s_steps_fired++;
        }
        return;
    }
    if (s_tick >= s_pause_seen + (unsigned)s_steps_fired) {
        g_api->host_control_set_num(self, h_pause, 0.0);
        s_resumed_at = s_tick;
        g_api->log(self, OP_MOD_LOG_INFO, "hc: resumed tick=%u steps=%d", s_tick, s_steps_fired);
        s_steps_left = -1;
    }
}

/** @brief Toggle hook: log the fov the row holds, which the engine restored when the mod was disabled. */
static void on_toggle(CPUState* cpu, int on) {
    (void)cpu;
    double v = -1.0;
    if (h_fov >= 0) (void)g_api->host_control_get_num(g_self, h_fov, &v);
    g_api->log(g_self, OP_MOD_LOG_INFO, "hc: toggle on=%d fov=%g", on, v);
}

/** @brief Log the summary line the harness parses. */
static void on_shutdown(void) {
    g_api->log(g_self, OP_MOD_LOG_INFO,
               "hostctl-probe: summary mode=%d rows=%d changed=%d failed=%d skipped=%d "
               "gp_refused=%d gp_accepted=%d ready=%d host_runs=%u steps=%d role=%d "
               "hold_stage=%d turbo_last=%g",
               g_mode, s_nrows, s_changed, s_failed, s_skipped, s_gp_refused, s_gp_accepted,
               s_ready, s_host_runs, s_steps_fired, g_role, s_hold_stage, s_turbo_last);
}

int openpete_mod_entry(const openpete_mod_api_t* api, openpete_mod_t* self) {
    g_api = api; g_self = self;
    g_mode     = (int)api->config_int(self, "mode", 1);
    g_start    = (unsigned)api->config_int(self, "start", 120);
    g_pause_at = (unsigned)api->config_int(self, "pause_at", 0);
    g_rewind   = (unsigned)api->config_int(self, "rewind_ticks", 0);
    g_hold_at  = (unsigned)api->config_int(self, "hold_at", 0);
    g_role     = (int)api->config_int(self, "hold_role", 1);
    h_pause       = api->host_control_find(self, "pause");
    h_step        = api->host_control_find(self, "frame_step");
    h_slot        = api->host_control_find(self, "state_slot");
    h_teleport    = api->host_control_find(self, "teleport");
    h_rewind_hold = api->host_control_find(self, "rewind_hold");
    h_freecam     = api->host_control_find(self, "freecam");
    h_fov         = api->host_control_find(self, "fov");
    h_turbo       = api->host_control_find(self, "turbo");
    s_host_write  = g_mode != 2;
    enumerate();
    if (api->register_host_hook(self, on_host) != 0) return -1;
    if (api->register_shutdown_hook(self, on_shutdown) != 0) return -1;
    if (api->register_toggle_hook(self, on_toggle) != 0) return -1;
#if OPENPETE_GAME_SPYRO1
    return api->override_name(self, "GamestateDraw", on_tick);
#elif OPENPETE_GAME_SPYRO2
    return api->override_addr(self, 0x8001D87Cu, on_tick);   /* the camera clock, once per tick */
#elif OPENPETE_GAME_SPYRO3
    return api->override_addr(self, 0x8001204Cu, on_tick);   /* the camera clock, once per tick */
#else
#error "hostctl-probe: no per-tick binding for this game"
#endif
}
