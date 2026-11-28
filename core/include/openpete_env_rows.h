/* openpete_env_rows.h - the values of the environment variables a running
 * process edits, held apart from the process environment.
 *
 * glibc's setenv of a name the environment does not hold reallocates the
 * environ array and frees the old one, and getenv walks that array with no
 * lock, so a setenv on one thread can free the array a getenv on another
 * thread (a renderer worker, a driver thread) is reading. The process
 * environment is therefore written only at boot, before other threads
 * start. A variable the program edits while it runs (a live knob registry
 * row, core/config/knob_registry.c) is a slot here instead: seeded once
 * from the environment at boot, then read and written only through this
 * interface. A write publishes an immutable copy of the value with one
 * atomic pointer store, so a reader on any thread sees the old value or
 * the new one, never a partial one.
 *
 * Copies are never freed: each slot keeps every distinct value it has held
 * and a write of a value held before republishes that copy, so the memory a
 * slot holds is bounded by the distinct values written to it, and a pointer
 * a reader received stays valid for the life of the process.
 */
#ifndef OPENPETE_ENV_ROWS_H
#define OPENPETE_ENV_ROWS_H

#ifdef __cplusplus
extern "C" {
#endif

/* Slots the store holds. */
#define OP_ENVROW_MAX 96

/** @brief Create the slot for an environment variable, holding its value in the process environment now.
 *
 * Called at boot, after the last write to the process environment and
 * before a thread reads the variable through op_envrow_get. The slot is
 * published with release order, so a reader on another thread that finds
 * it sees its seeded value. Seeding a name that already has a slot reads
 * the environment again into that slot.
 * @param name The variable.
 * @return 0, or -1 when the name is NULL or every slot is taken. */
int op_envrow_seed(const char* name);

/** @brief Read a variable: its slot's current value, else the process environment.
 *
 * A set-but-empty value reads as "" and an unset one as NULL, in the slot
 * as in the environment. A name with no slot reads getenv, which is safe
 * because nothing writes the process environment after boot.
 * @param name The variable.
 * @return The value, valid for the life of the process when it came from a slot; NULL when unset. */
const char* op_envrow_get(const char* name);

/** @brief Report whether a variable has a slot.
 *
 * @param name The variable.
 * @return 1 when op_envrow_seed created a slot for it, else 0. */
int op_envrow_has(const char* name);

/** @brief Publish a new value for a variable's slot.
 *
 * The value is copied (or a copy the slot held before is reused) and the
 * copy's pointer stored with release order. Writers on several threads are
 * serialized; readers never wait.
 * @param name The variable.
 * @param value The new value; NULL unsets it, "" sets it empty.
 * @return 0, or -1 when the name has no slot or the copy cannot be allocated. */
int op_envrow_set(const char* name, const char* value);

#ifdef __cplusplus
}
#endif

#endif /* OPENPETE_ENV_ROWS_H */
