// core/config/knob_request.c - the knob request queue and the one writer of
// row values. Producers on any thread append to a bounded FIFO under one
// mutex; the host loop takes the whole batch at the top of its iteration
// and applies it in order through knob_write_*, the only caller of a row's
// setter. A row is named by its id in the queue, since openpete_knob_add's
// insert moves rows within the table.

#include "openpete_knobs.h"

#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "openpete_thread_roles.h"

/* Requests a drain takes at once; a producer beyond it is refused. */
#define KQ_MAX 512
/* Bytes a call request carries. */
#define KQ_ARG_MAX 96

typedef enum { KQ_NUM = 0, KQ_STR, KQ_CALL } kq_kind_t;

/* One queued request. */
typedef struct {
    unsigned char kind;           /* kq_kind_t */
    knob_writer_t w;
    const char   *id;             /* KQ_NUM, KQ_STR: the row id */
    double        num;            /* KQ_NUM */
    char          str[KNOB_STR_MAX];  /* KQ_STR */
    void        (*fn)(const void *arg, knob_writer_t w);   /* KQ_CALL */
    unsigned char arg[KQ_ARG_MAX];                         /* KQ_CALL */
} kq_entry_t;

static const op_lock_cap_t   s_kq_lock;
static SDL_Mutex            *s_kq_mx;
static atomic_int         s_kq_once;
static kq_entry_t            s_kq[KQ_MAX] OP_GUARDED_BY_CAP(s_kq_lock);
static int                   s_kq_n OP_GUARDED_BY_CAP(s_kq_lock);
static kq_entry_t            s_kq_batch[KQ_MAX] OP_GUARDED_BY(sim);
static _Atomic(knob_write_observer_fn) s_observer;
static _Atomic(unsigned (*)(void))     s_tick_fn;

/** @brief Take the queue lock, creating its mutex on the first call from any thread. */
static void kq_lock(void) OP_ACQUIRE_CAP(s_kq_lock) OP_NO_THREAD_SAFETY_ANALYSIS
{
    /* 0 unmade, 1 being made, 2 ready. */
    if (atomic_load_explicit(&s_kq_once, memory_order_acquire) != 2) {
        if (atomic_compare_exchange_strong(&s_kq_once, &(int){0}, 1)) {
            s_kq_mx = SDL_CreateMutex();
            atomic_store_explicit(&s_kq_once, 2, memory_order_release);
        } else {
            while (atomic_load_explicit(&s_kq_once, memory_order_acquire) != 2) SDL_Delay(0);
        }
    }
    SDL_LockMutex(s_kq_mx);
}

/** @brief Release the queue lock. */
static void kq_unlock(void) OP_RELEASE_CAP(s_kq_lock) OP_NO_THREAD_SAFETY_ANALYSIS
{
    SDL_UnlockMutex(s_kq_mx);
}

/** @brief Append one request under the queue lock.
 * @param e The request.
 * @return 0, or -1 when the queue is full. */
static int kq_push(const kq_entry_t *e)
{
    kq_lock();
    const int ok = s_kq_n < KQ_MAX;
    if (ok) s_kq[s_kq_n++] = *e;
    kq_unlock();
    return ok ? 0 : -1;
}

int knob_request_num(const knob_desc_t *k, double v, knob_writer_t w)
{
    if (!k || !k->id || k->mut != KNOB_LIVE || k->type == KNOB_STRING) return -1;
    kq_entry_t e;
    e.kind = KQ_NUM;
    e.w    = w;
    e.id   = k->id;
    e.num  = k->type == KNOB_ACTION ? 1.0 : v;
    e.str[0] = '\0';
    e.fn   = NULL;
    return kq_push(&e);
}

int knob_request_str(const knob_desc_t *k, const char *v, knob_writer_t w)
{
    if (!k || !k->id || !v || k->mut != KNOB_LIVE || k->type != KNOB_STRING) return -1;
    const size_t n = strlen(v);
    if (n >= KNOB_STR_MAX) return -1;
    kq_entry_t e;
    e.kind = KQ_STR;
    e.w    = w;
    e.id   = k->id;
    e.num  = 0.0;
    memcpy(e.str, v, n + 1);
    e.fn   = NULL;
    return kq_push(&e);
}

int knob_request_call(void (*fn)(const void *arg, knob_writer_t w),
                      const void *arg, size_t n, knob_writer_t w)
{
    if (!fn || n > KQ_ARG_MAX || (n && !arg)) return -1;
    kq_entry_t e;
    e.kind = KQ_CALL;
    e.w    = w;
    e.id   = NULL;
    e.num  = 0.0;
    e.str[0] = '\0';
    e.fn   = fn;
    memset(e.arg, 0, sizeof e.arg);
    if (n) memcpy(e.arg, arg, n);
    return kq_push(&e);
}

/** @brief Stamp the writer on a row and hand the write to the observer.
 * @param k The row.
 * @param w The writer.
 * @param rc The setter's return code; the stamp is made only on 0.
 * @param v The numeric value.
 * @param s The text, or NULL. */
static void kq_written(knob_desc_t *k, knob_writer_t w, int rc, double v, const char *s)
{
    if (rc == 0 && k->type != KNOB_ACTION) {
        k->last_writer     = w.kind;
        k->last_writer_mod = w.mod;
        unsigned (*tick)(void) = atomic_load(&s_tick_fn);
        k->last_tick       = tick ? tick() : 0u;
    }
    const knob_write_observer_fn obs = atomic_load(&s_observer);
    if (obs) obs(k, w, rc, v, s);
}

/** @brief Report whether a writer writes as a mod's holder: a mod's write or a restore made for a mod. */
static int kq_mod_writer(knob_writer_t w)
{
    return w.kind == KNOB_WRITER_MOD || w.kind == KNOB_WRITER_RESTORE;
}

int knob_write_num(knob_desc_t *k, double v, knob_writer_t w)
{
    if (!k || !k->set_num) return -1;
    const int rc = k->set_hold ? k->set_hold(k, v, kq_mod_writer(w) ? w.mod : NULL)
                               : k->set_num(k, v);
    kq_written(k, w, rc, v, NULL);
    return rc;
}

int knob_write_str(knob_desc_t *k, const char *v, knob_writer_t w)
{
    if (!k || !k->set_str || !v) return -1;
    const int rc = k->set_str(k, v);
    kq_written(k, w, rc, 0.0, v);
    return rc;
}

/** @brief Report whether two writers hold one hold: the same mod's writes, or two writers that are not mods. */
static int kq_same_holder(knob_writer_t a, knob_writer_t b)
{
    const char *ha = kq_mod_writer(a) ? a.mod : NULL, *hb = kq_mod_writer(b) ? b.mod : NULL;
    return ha == hb || (ha && hb && !strcmp(ha, hb));
}

/** @brief Report whether a later request of the batch writes the same row's value, so this one is replaced.
 *
 * On a HOLD row only a later request of the same holder replaces it, since
 * each holder's write sets its own hold.
 * @param b The batch.
 * @param n Its length.
 * @param i The request's index. */
static int kq_replaced(const kq_entry_t *b, int n, int i)
{
    if (b[i].kind == KQ_CALL) return 0;
    const knob_desc_t *k = knob_registry_find(b[i].id);
    if (!k || k->type == KNOB_ACTION) return 0;
    const int hold = k->set_hold != NULL;
    for (int j = i + 1; j < n; j++)
        if (b[j].kind == b[i].kind && !strcmp(b[j].id, b[i].id) &&
            (!hold || kq_same_holder(b[j].w, b[i].w)))
            return 1;
    return 0;
}

int knob_queue_drain(void) OP_REQUIRES(sim)
{
    kq_lock();
    const int n = s_kq_n;
    if (n) memcpy(s_kq_batch, s_kq, (size_t)n * sizeof s_kq[0]);
    s_kq_n = 0;
    kq_unlock();
    int applied = 0;
    for (int i = 0; i < n; i++) {
        const kq_entry_t *e = &s_kq_batch[i];
        if (e->kind == KQ_CALL) {
            e->fn(e->arg, e->w);
            applied++;
            continue;
        }
        if (kq_replaced(s_kq_batch, n, i)) continue;
        knob_desc_t *k = knob_registry_find(e->id);
        if (!k) continue;
        if (e->kind == KQ_STR) (void)knob_write_str(k, e->str, e->w);
        else                   (void)knob_write_num(k, e->num, e->w);
        applied++;
    }
    return applied;
}

int knob_queue_pending_num(const knob_desc_t *k, double *out)
{
    if (!k || !k->id || !out) return 0;
    int found = 0;
    kq_lock();
    for (int i = s_kq_n - 1; i >= 0 && !found; i--)
        if (s_kq[i].kind == KQ_NUM && !strcmp(s_kq[i].id, k->id)) {
            *out  = s_kq[i].num;
            found = 1;
        }
    kq_unlock();
    return found;
}

void knob_set_write_observer(knob_write_observer_fn fn) { atomic_store(&s_observer, fn); }

void knob_set_tick_source(unsigned (*fn)(void)) { atomic_store(&s_tick_fn, fn); }

const char *knob_enum_token(const knob_desc_t *k, int i)
{
    if (!k || i < 0 || i >= k->enum_count) return NULL;
    if (k->enum_tokens) return k->enum_tokens[i];
    return k->enum_values ? k->enum_values[i] : NULL;
}
