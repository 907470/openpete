// core/include/openpete_hold.h - a HOLD row's holders: one count per holder
// (a mod id, or NULL for the writers that are not mods), combined as the
// largest. A BOOL HOLD row holds 1 per holder and reads held while the
// largest is nonzero; the INT HOLD row rewind_hold holds a remaining count
// per holder, counted down together.
#ifndef OPENPETE_HOLD_H
#define OPENPETE_HOLD_H

#include <stdatomic.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Holders one set records; a put past it is refused. */
#define OPENPETE_HOLD_HOLDERS 64

/* One HOLD row's holders. Zero-initialised storage is an empty set. Every
 * mutation takes `lock`; `max` is the published largest count, read with
 * one atomic load from any thread. */
typedef struct {
    atomic_flag lock;
    int         n;
    const char *holder[OPENPETE_HOLD_HOLDERS];
    int         count[OPENPETE_HOLD_HOLDERS];
    atomic_int  max;
} openpete_hold_set_t;

/** @brief Set one holder's count, replacing its previous one; 0 releases that holder only.
 *
 * Holders are matched by text; NULL is the holder of every writer that is
 * not a mod (the overlay, the menu, a harness).
 * @param s The set.
 * @param holder The holder: a mod id, or NULL.
 * @param count The count, 0 or more.
 * @return 0, or -1 for a negative count or a full set. */
int openpete_hold_put(openpete_hold_set_t *s, const char *holder, int count);

/** @brief Return the largest count any holder holds, 0 when none holds.
 * @param s The set.
 * @return The largest count. */
int openpete_hold_max(openpete_hold_set_t *s);

/** @brief Return one holder's count.
 * @param s The set.
 * @param holder The holder: a mod id, or NULL.
 * @return The count, 0 when the holder holds nothing. */
int openpete_hold_of(openpete_hold_set_t *s, const char *holder);

/** @brief Count every holder down by one, releasing each that reaches 0.
 * @param s The set. */
void openpete_hold_step(openpete_hold_set_t *s);

/** @brief Release every holder.
 * @param s The set. */
void openpete_hold_clear(openpete_hold_set_t *s);

#ifdef __cplusplus
}
#endif

#endif /* OPENPETE_HOLD_H */
