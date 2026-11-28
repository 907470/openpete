// knob_queue_test - the knob request queue (core/config/knob_request.c)
// and the camera-lock pose mailbox (core/ui/camlock.c).
//
// Single-thread cases: requests apply in queue order across rows and call
// entries; a value write replaced by a later write to the same row in one
// drain is skipped, so the last applies at its own position; an ACTION
// fires once per request; a request queued by a call the drain makes waits
// for the next drain; the writer stamp and the pending-value peek; a HOLD
// row (core/runtime/host_hold.c) keeps one hold per holder through the
// queue and combines them as the largest.
// Thread cases: four producer threads queue call requests carrying
// (thread, sequence) while the main thread drains; every request applies
// once and each thread's sequence applies in order. Four threads set
// mailbox poses while the main thread applies and publishes and a reader
// thread reads the published pose. Built twice: plain, and with
// -fsanitize=thread for the ThreadSanitizer rows; KNOB_QUEUE_PLANT=1 adds
// an unsynchronized counter written by every producer, which the TSan row
// must report.

#include "openpete_knobs.h"
#include "openpete_camlock.h"
#include "openpete_freecam.h"
#include "openpete_hold.h"
#include "openpete_thread_roles.h"

#include <SDL3/SDL.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- stubs: a three-row registry and camlock's collaborators ---------- */

static char s_order[256];     /* the setter calls, in order */
static int  s_fires;

/** @brief Append a tag to the setter-call log. */
static void note(const char *tag)
{
    strncat(s_order, tag, sizeof s_order - strlen(s_order) - 1);
}

static double s_a, s_b;
static char   s_s[KNOB_STR_MAX];
/** @brief Row a's setter. */
static int a_set(knob_desc_t *k, double v) { (void)k; s_a = v; note("a"); return 0; }
/** @brief Row b's setter. */
static int b_set(knob_desc_t *k, double v) { (void)k; s_b = v; note("b"); return 0; }
/** @brief Row s's setter. */
static int s_set(knob_desc_t *k, const char *v) { (void)k; snprintf(s_s, sizeof s_s, "%s", v); note("s"); return 0; }
/** @brief Row go's fire. */
static int go_fire(knob_desc_t *k, double v) { (void)k; (void)v; s_fires++; note("!"); return 0; }

/* The HOLD row's holders and the count of its setter calls. */
static openpete_hold_set_t s_holds;
static int s_hold_calls;
/** @brief The HOLD row's setter: set the writer's own hold. */
static int h_set_hold(knob_desc_t *k, double v, const char *holder)
{
    (void)k;
    s_hold_calls++;
    return openpete_hold_put(&s_holds, holder, (int)v);
}
/** @brief The HOLD row's NULL-holder setter. */
static int h_set(knob_desc_t *k, double v) { return h_set_hold(k, v, NULL); }

#define N_ROWS 5
static knob_desc_t s_rows[N_ROWS];

/** @brief Fill the stub registry. */
static void rows_init(void)
{
    memset(s_rows, 0, sizeof s_rows);
    s_rows[0].id = "a";  s_rows[0].type = KNOB_INT;    s_rows[0].mut = KNOB_LIVE; s_rows[0].set_num = a_set;
    s_rows[1].id = "b";  s_rows[1].type = KNOB_INT;    s_rows[1].mut = KNOB_LIVE; s_rows[1].set_num = b_set;
    s_rows[2].id = "s";  s_rows[2].type = KNOB_STRING; s_rows[2].mut = KNOB_LIVE; s_rows[2].set_str = s_set;
    s_rows[3].id = "go"; s_rows[3].type = KNOB_ACTION; s_rows[3].mut = KNOB_LIVE; s_rows[3].set_num = go_fire;
    s_rows[4].id = "h";  s_rows[4].type = KNOB_INT;    s_rows[4].mut = KNOB_LIVE; s_rows[4].set_num = h_set;
    s_rows[4].set_hold = h_set_hold; s_rows[4].flags = KNOB_FLAG_HOLD;
}

knob_desc_t *knob_registry_find(const char *id)
{
    for (int i = 0; i < N_ROWS; i++)
        if (!strcmp(s_rows[i].id, id)) return &s_rows[i];
    return NULL;
}

void openpete_freecam_get_axes(openpete_freecam_axes *out) { memset(out, 0, sizeof *out); }
void openpete_freecam_look_counts(long long *x, long long *y) { *x = 0; *y = 0; }
float openpete_freecam_mouse_sensitivity(void) { return 1.0f; }
int openpete_freecam_speed_index(void) { return 2; }
void openpete_host_mouse_probe_log(const char *who, const char *fmt, ...) { (void)who; (void)fmt; }

/* ---- checks -------------------------------------------------------------- */

static int s_failed;

/** @brief Record a failed expectation. */
static void expect(int ok, const char *what)
{
    if (!ok) {
        s_failed++;
        fprintf(stderr, "FAIL: %s\n", what);
    }
}

/** @brief A call request that appends its byte to the setter-call log. */
static void call_note(const void *arg, knob_writer_t w)
{
    (void)w;
    char tag[2] = { *(const char *)arg, 0 };
    note(tag);
}

/** @brief A call request that queues another call, which must wait for the next drain. */
static void call_requeue(const void *arg, knob_writer_t w)
{
    (void)arg;
    note("r");
    (void)knob_request_call(call_note, "n", 1, w);
}

/** @brief Order, coalescing, fires, re-queue, writer stamp and the pending peek. */
static void single_thread_cases(void) OP_REQUIRES(sim)
{
    const knob_writer_t mod = { KNOB_WRITER_MOD, "m1" };
    rows_init();
    s_order[0] = '\0';
    knob_request_num(&s_rows[0], 1, mod);
    knob_request_num(&s_rows[1], 2, mod);
    knob_request_call(call_note, "c", 1, mod);
    knob_request_num(&s_rows[3], 0, mod);
    knob_request_num(&s_rows[0], 3, mod);       /* replaces the first a */
    knob_request_str(&s_rows[2], "x,y", mod);
    knob_request_num(&s_rows[3], 0, mod);
    double peek = 0;
    expect(knob_queue_pending_num(&s_rows[0], &peek) && peek == 3, "pending peek reads the newest a");
    expect(knob_queue_drain() == 6, "six requests applied (one a replaced)");
    expect(!strcmp(s_order, "bc!as!"), "queue order across rows, calls and fires");
    expect(s_a == 3 && s_b == 2 && !strcmp(s_s, "x,y") && s_fires == 2, "applied values");
    expect(s_rows[0].last_writer == KNOB_WRITER_MOD && !strcmp(s_rows[0].last_writer_mod, "m1"),
           "writer stamp");
    expect(!knob_queue_pending_num(&s_rows[0], &peek), "no pending value after the drain");
    s_order[0] = '\0';
    knob_request_call(call_requeue, NULL, 0, mod);
    knob_queue_drain();
    expect(!strcmp(s_order, "r"), "a request queued inside the drain waits");
    knob_queue_drain();
    expect(!strcmp(s_order, "rn"), "and applies at the next drain");
    expect(knob_request_str(&s_rows[0], "1", mod) == -1, "a string write to a numeric row is refused");
    expect(knob_request_num(&s_rows[2], 1, mod) == -1, "a numeric write to a string row is refused");
}

#define PRODUCERS 4
#define PER_PRODUCER 4000

static int      s_last_seq[PRODUCERS];     /* drain thread only */
static long     s_applied;                 /* drain thread only */
static int      s_out_of_order;            /* drain thread only */
static SDL_AtomicInt s_done;
static long     s_plant;                   /* written without a lock when planted */
static int      s_plant_on;

/** @brief A call request carrying (thread, sequence): counts it and checks the thread's order. */
static void call_seq(const void *arg, knob_writer_t w)
{
    (void)w;
    int v[2];
    memcpy(v, arg, sizeof v);
    if (v[1] != s_last_seq[v[0]] + 1) s_out_of_order++;
    s_last_seq[v[0]] = v[1];
    s_applied++;
}

/** @brief Producer thread: queue PER_PRODUCER sequenced calls, retrying while the queue is full. */
static int producer(void *p)
{
    const int id = (int)(intptr_t)p;
    const knob_writer_t w = { KNOB_WRITER_MOD, "m" };
    for (int i = 1; i <= PER_PRODUCER; i++) {
        const int v[2] = { id, i };
        while (knob_request_call(call_seq, v, sizeof v, w) != 0) SDL_Delay(0);
        if (s_plant_on) s_plant++;
    }
    SDL_AddAtomicInt(&s_done, 1);
    return 0;
}

/** @brief Mailbox writer thread: set poses until the main thread stops. */
static int mb_writer(void *p)
{
    const double base = (double)(intptr_t)p;
    for (int i = 0; i < 20000; i++) {
        const double v[5] = { base, base + 1, base + 2, (double)i, 0 };
        openpete_camlock_mailbox_set(OPENPETE_CAMLOCK_POSE_POS | OPENPETE_CAMLOCK_POSE_YAW, v);
    }
    SDL_AddAtomicInt(&s_done, 1);
    return 0;
}

/** @brief Published-pose reader thread: a read pose is never torn (y = x + 1, z = x + 2). */
static int mb_reader(void *p)
{
    int *torn = p;
    while (SDL_GetAtomicInt(&s_done) < PRODUCERS) {
        double v[6];
        if (openpete_camlock_published_pose(v) && (v[1] != v[0] + 1 || v[2] != v[0] + 2)) (*torn)++;
    }
    return 0;
}

/** @brief Producers against the drain, then mailbox writers against the extraction and a reader. */
static void thread_cases(void) OP_REQUIRES(sim)
{
    SDL_Thread *t[PRODUCERS];
    SDL_SetAtomicInt(&s_done, 0);
    for (int i = 0; i < PRODUCERS; i++)
        t[i] = SDL_CreateThread(producer, "kq-producer", (void *)(intptr_t)i);
    while (SDL_GetAtomicInt(&s_done) < PRODUCERS) knob_queue_drain();
    for (int i = 0; i < PRODUCERS; i++) SDL_WaitThread(t[i], NULL);
    knob_queue_drain();
    expect(s_applied == (long)PRODUCERS * PER_PRODUCER, "every queued call applied once");
    expect(s_out_of_order == 0, "each producer's calls applied in its order");

    SDL_SetAtomicInt(&s_done, 0);
    openpete_camlock_toggle();                       /* engage */
    openpete_camlock_set_pose(0, 1, 2, 0, 0);        /* latch */
    int torn = 0;
    SDL_Thread *r = SDL_CreateThread(mb_reader, "mb-reader", &torn);
    for (int i = 0; i < PRODUCERS; i++)
        t[i] = SDL_CreateThread(mb_writer, "mb-writer", (void *)(intptr_t)(i * 100));
    int taken = 0;
    while (SDL_GetAtomicInt(&s_done) < PRODUCERS) {
        taken += openpete_camlock_mailbox_apply();
        openpete_camlock_publish();
    }
    for (int i = 0; i < PRODUCERS; i++) SDL_WaitThread(t[i], NULL);
    SDL_WaitThread(r, NULL);
    expect(taken > 0, "the extraction took mailbox poses");
    expect(torn == 0, "no published pose read torn");
    fprintf(stderr, "knob_queue_test: %ld calls applied, %d mailbox poses taken\n", s_applied, taken);
}

/** @brief The drain's thread: binds sim, as the host loop's thread holds it, and runs every case.
 * @param p Unused. */
/** @brief A HOLD row keeps one hold per holder: one holder's write never replaces or releases another's, in one drain or across drains, and the row reads the largest. */
static void hold_cases(void) OP_REQUIRES(sim)
{
    const knob_writer_t m1 = { KNOB_WRITER_MOD, "m1" }, m2 = { KNOB_WRITER_MOD, "m2" };
    const knob_writer_t r1 = { KNOB_WRITER_RESTORE, "m1" };
    const knob_writer_t ov = knob_writer(KNOB_WRITER_OVERLAY);
    rows_init();
    openpete_hold_clear(&s_holds);
    s_hold_calls = 0;
    knob_request_num(&s_rows[4], 1, m1);
    knob_request_num(&s_rows[4], 0, m2);        /* m2 holds nothing: releases nothing of m1's */
    knob_queue_drain();
    expect(s_hold_calls == 2 && openpete_hold_max(&s_holds) == 1,
           "two holders in one drain both apply; a release by one leaves the other's hold");
    knob_request_num(&s_rows[4], 20, m1);
    knob_request_num(&s_rows[4], 5, m2);
    knob_queue_drain();
    expect(openpete_hold_max(&s_holds) == 20 && openpete_hold_of(&s_holds, "m2") == 5,
           "holds combine as the largest remaining count");
    for (int i = 0; i < 5; i++) openpete_hold_step(&s_holds);
    expect(openpete_hold_max(&s_holds) == 15 && openpete_hold_of(&s_holds, "m2") == 0,
           "a step counts every holder down; m2 runs out first");
    s_hold_calls = 0;
    knob_request_num(&s_rows[4], 3, m2);
    knob_request_num(&s_rows[4], 7, m2);        /* replaces m2's 3 */
    knob_request_num(&s_rows[4], 2, ov);
    knob_queue_drain();
    expect(s_hold_calls == 2 && openpete_hold_of(&s_holds, "m2") == 7 &&
           openpete_hold_of(&s_holds, NULL) == 2,
           "a holder's later request in one drain replaces its own; the overlay holds as NULL");
    knob_request_num(&s_rows[4], 0, r1);        /* a restore for m1 releases m1's hold only */
    knob_queue_drain();
    expect(openpete_hold_of(&s_holds, "m1") == 0 && openpete_hold_max(&s_holds) == 7,
           "a restore made for a mod releases that mod's hold alone");
    expect(openpete_hold_put(&s_holds, "m1", -1) == -1, "a negative count is refused");
    openpete_hold_clear(&s_holds);
    expect(openpete_hold_max(&s_holds) == 0, "clear releases every holder");
}

static int drain_main(void *p)
{
    (void)p;
    OP_ROLE_BIND(sim);
    single_thread_cases();
    hold_cases();
    thread_cases();
    return 0;
}

int main(void)
{
    const char *plant = getenv("KNOB_QUEUE_PLANT");
    s_plant_on = plant && *plant == '1';
    SDL_WaitThread(SDL_CreateThread(drain_main, "kq-drain", NULL), NULL);
    if (s_failed) {
        fprintf(stderr, "knob_queue_test: %d failure(s)\n", s_failed);
        return 1;
    }
    fprintf(stderr, "knob_queue_test: PASS%s\n", s_plant_on ? " (race planted)" : "");
    return 0;
}
