// core/runtime/host_hold.c - a HOLD row's holders (openpete_hold.h): one
// count per holder, combined as the largest, so one holder's release never
// releases another's hold.

#include "openpete_hold.h"

#include <string.h>

/** @brief Take the set's lock, spinning. */
static void hold_lock(openpete_hold_set_t *s)
{
    while (atomic_flag_test_and_set_explicit(&s->lock, memory_order_acquire)) {}
}

/** @brief Release the set's lock. */
static void hold_unlock(openpete_hold_set_t *s)
{
    atomic_flag_clear_explicit(&s->lock, memory_order_release);
}

/** @brief Report whether two holders are the same: both NULL, or equal text. */
static int hold_same(const char *a, const char *b)
{
    return a == b || (a && b && !strcmp(a, b));
}

/** @brief Publish the largest count; the caller holds the lock. */
static void hold_publish_locked(openpete_hold_set_t *s)
{
    int m = 0;
    for (int i = 0; i < s->n; i++)
        if (s->count[i] > m) m = s->count[i];
    atomic_store_explicit(&s->max, m, memory_order_release);
}

/** @brief Drop the holders whose count is 0, keeping the others' order; the caller holds the lock. */
static void hold_compact_locked(openpete_hold_set_t *s)
{
    int o = 0;
    for (int i = 0; i < s->n; i++)
        if (s->count[i] > 0) {
            s->holder[o] = s->holder[i];
            s->count[o++] = s->count[i];
        }
    s->n = o;
}

int openpete_hold_put(openpete_hold_set_t *s, const char *holder, int count)
{
    if (count < 0) return -1;
    int rc = 0;
    hold_lock(s);
    int i = 0;
    while (i < s->n && !hold_same(s->holder[i], holder)) i++;
    if (i == s->n && count > 0) {
        if (s->n < OPENPETE_HOLD_HOLDERS) s->holder[s->n++] = holder;
        else rc = -1;
    }
    if (rc == 0 && i < s->n) s->count[i] = count;
    hold_compact_locked(s);
    hold_publish_locked(s);
    hold_unlock(s);
    return rc;
}

int openpete_hold_max(openpete_hold_set_t *s)
{
    return atomic_load_explicit(&s->max, memory_order_acquire);
}

int openpete_hold_of(openpete_hold_set_t *s, const char *holder)
{
    int v = 0;
    hold_lock(s);
    for (int i = 0; i < s->n; i++)
        if (hold_same(s->holder[i], holder)) v = s->count[i];
    hold_unlock(s);
    return v;
}

void openpete_hold_step(openpete_hold_set_t *s)
{
    hold_lock(s);
    for (int i = 0; i < s->n; i++)
        if (s->count[i] > 0) s->count[i]--;
    hold_compact_locked(s);
    hold_publish_locked(s);
    hold_unlock(s);
}

void openpete_hold_clear(openpete_hold_set_t *s)
{
    hold_lock(s);
    s->n = 0;
    hold_publish_locked(s);
    hold_unlock(s);
}
