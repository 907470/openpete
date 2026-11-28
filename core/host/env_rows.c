/* env_rows.c - the edited environment variables' values. See
 * openpete_env_rows.h. */

#include "openpete_env_rows.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

/* One value a slot has held; the list never shrinks. */
typedef struct envrow_val {
    struct envrow_val* next;
    char s[];
} envrow_val_t;

/* Slot i: its variable's name (immutable once published through s_n), its
 * published value (NULL when unset, ENVROW_PASS when released to the
 * process environment) and the head of every value it has held. Every member is atomic: readers load the name and value without the
 * lock; the held lists change only under s_lock. */
static _Atomic(const char*) s_names[OP_ENVROW_MAX];
static _Atomic(const char*) s_vals[OP_ENVROW_MAX];
static _Atomic(envrow_val_t*) s_held[OP_ENVROW_MAX];
static atomic_int s_n;      /* published slots */
static atomic_int s_lock;   /* 1 while a seed or write runs: serializes them */

/* The value of a released slot (op_envrow_release): read getenv. */
static const char s_pass[1];
#define ENVROW_PASS s_pass

/** @brief Take the writers' lock. */
static void envrow_lock(void) {
    int idle = 0;
    while (!atomic_compare_exchange_weak_explicit(&s_lock, &idle, 1, memory_order_acquire,
                                                  memory_order_relaxed))
        idle = 0;
}

/** @brief Release the writers' lock. */
static void envrow_unlock(void) { atomic_store_explicit(&s_lock, 0, memory_order_release); }

/** @brief Index of a variable's published slot, or -1.
 * @param name The variable.
 * @return The index, or -1 when it has none. */
static int envrow_find(const char* name) {
    const int n = atomic_load_explicit(&s_n, memory_order_acquire);
    for (int i = 0; name && i < n; i++)
        if (!strcmp(atomic_load_explicit(&s_names[i], memory_order_relaxed), name)) return i;
    return -1;
}

/** @brief The slot's copy of a value, made on its first write; called under the lock.
 * @param i The slot.
 * @param value The value; NULL for unset.
 * @param out Receives the copy, NULL for unset.
 * @return 0, or -1 when the copy cannot be allocated. */
static int envrow_intern(int i, const char* value, const char** out) {
    *out = NULL;
    if (!value) return 0;
    envrow_val_t* head = atomic_load_explicit(&s_held[i], memory_order_relaxed);
    for (envrow_val_t* v = head; v; v = v->next)
        if (!strcmp(v->s, value)) { *out = v->s; return 0; }
    const size_t len = strlen(value);
    envrow_val_t* v = (envrow_val_t*)malloc(sizeof *v + len + 1);
    if (!v) return -1;
    memcpy(v->s, value, len + 1);
    v->next = head;
    atomic_store_explicit(&s_held[i], v, memory_order_relaxed);
    *out = v->s;
    return 0;
}

/** @brief Claim the next free slot for a variable; called under the lock, published by the caller.
 * @param name The variable.
 * @return The slot, or -1 when every slot is taken or the name cannot be copied. */
static int envrow_claim(const char* name) {
    const int i = atomic_load_explicit(&s_n, memory_order_relaxed);
    if (i >= OP_ENVROW_MAX) return -1;
    const size_t len = strlen(name);
    char* copy = (char*)malloc(len + 1);
    if (!copy) return -1;
    memcpy(copy, name, len + 1);
    atomic_store_explicit(&s_names[i], copy, memory_order_relaxed);
    return i;
}

/** @brief Find or claim a variable's slot; called under the lock.
 * @param name The variable.
 * @param fresh Receives 1 when the slot was claimed now and is not yet published.
 * @return The slot, or -1 when every slot is taken or the name cannot be copied. */
static int envrow_find_or_claim(const char* name, int* fresh) {
    int i = envrow_find(name);
    *fresh = i < 0;
    if (*fresh) i = envrow_claim(name);
    return i;
}

/** @brief Store a slot's value and, for a fresh slot, publish the slot; called under the lock.
 * @param i The slot.
 * @param fresh 1 when the slot was claimed by this call.
 * @param copy The value: an interned copy, NULL or ENVROW_PASS. */
static void envrow_store(int i, int fresh, const char* copy) {
    atomic_store_explicit(&s_vals[i], copy, memory_order_release);
    if (fresh) atomic_store_explicit(&s_n, i + 1, memory_order_release);
}

int op_envrow_seed(const char* name) {
    if (!name) return -1;
    envrow_lock();
    int fresh;
    const int i = envrow_find_or_claim(name, &fresh);
    int rc = i < 0 ? -1 : 0;
    if (rc == 0 && (fresh || atomic_load_explicit(&s_vals[i], memory_order_relaxed) == ENVROW_PASS)) {
        const char* copy = NULL;
        rc = envrow_intern(i, getenv(name), &copy);
        if (rc == 0) envrow_store(i, fresh, copy);
    }
    envrow_unlock();
    return rc;
}

/** @brief A slot's value as a reader sees it: a released slot reads the process environment.
 * @param i The slot.
 * @return The value, NULL when unset. */
static const char* envrow_value(int i) {
    const char* v = atomic_load_explicit(&s_vals[i], memory_order_acquire);
    return v == ENVROW_PASS ? getenv(atomic_load_explicit(&s_names[i], memory_order_relaxed)) : v;
}

const char* op_envrow_get(const char* name) {
    const int i = envrow_find(name);
    if (i < 0) return name ? getenv(name) : NULL;
    return envrow_value(i);
}

int op_envrow_has(const char* name) { return envrow_find(name) >= 0; }

int op_envrow_set(const char* name, const char* value) {
    const int i = envrow_find(name);
    if (i < 0) return -1;
    envrow_lock();
    const char* copy = NULL;
    const int rc = envrow_intern(i, value, &copy);
    if (rc == 0) atomic_store_explicit(&s_vals[i], copy, memory_order_release);
    envrow_unlock();
    return rc;
}

int op_envrow_publish(const char* name, const char* value) {
    if (!name) return -1;
    envrow_lock();
    int fresh;
    const int i = envrow_find_or_claim(name, &fresh);
    const char* copy = NULL;
    const int rc = i < 0 ? -1 : envrow_intern(i, value, &copy);
    if (rc == 0) envrow_store(i, fresh, copy);
    envrow_unlock();
    return rc;
}

void op_envrow_release(const char* name) {
    const int i = envrow_find(name);
    if (i < 0) return;
    envrow_lock();
    atomic_store_explicit(&s_vals[i], ENVROW_PASS, memory_order_release);
    envrow_unlock();
}

void op_envrow_each(void (*fn)(const char* name, const char* value, void* ctx), void* ctx) {
    const int n = atomic_load_explicit(&s_n, memory_order_acquire);
    for (int i = 0; fn && i < n; i++)
        fn(atomic_load_explicit(&s_names[i], memory_order_relaxed), envrow_value(i), ctx);
}
