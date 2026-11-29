/* knob_env_race_test - live OPENPETE_* registry rows edited on one thread
 * while a second thread walks the process environment with getenv, as a
 * Vulkan driver thread does, and reads every live row through its accessor.
 *
 * glibc's setenv of a name the environment lacks reallocates the environ
 * array and frees the old one while getenv on another thread may be walking
 * it. A live row's edit therefore publishes the value in the row's slot
 * (openpete_env_rows.h) and never writes the environment. The test checks:
 *  - a variable set but empty at boot reads "" through its row, unset reads
 *    NULL, and a row whose variable the config stage published before the
 *    seed (op_envrow_publish) keeps the published value;
 *  - the reader saw only values the editor wrote, and ran (engagement);
 *  - after the edits every row reads the editor's last value, and the
 *    process environment still holds the boot values (no edit wrote it).
 * Built with -fsanitize=address, an edit that writes the environment trips a
 * heap-use-after-free in the reader's walk.
 *
 * The registry's host and renderer setters are the stubs of
 * knob_registry_test.c, included whole without its main. */
#define KNOB_REGISTRY_TEST_NO_MAIN
/* knob_registry_test.c's checks are unused here; only its stubs and fail(). */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"   // warning-ratchet: the included test file's checks run only in its own main
#include "knob_registry_test.c"
#pragma GCC diagnostic pop

#include "openpete_env_rows.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>

extern char** environ;

/* Edits the editor makes: every live row in turn, alternating set and unset. */
#define RACE_EDITS 40000
/* Rows the test drives at most. */
#define RACE_ROWS_MAX 96
/* The row whose variable is set but empty at boot; the editor skips it. */
#define RACE_EMPTY_ROW "OPENPETE_TERRAIN_UVALL"
/* The row the config stage publishes before the seed; the editor skips it. */
#define RACE_PUBLISHED_ROW "OPENPETE_TERRAIN_UVDBG"

static knob_desc_t* s_rows[RACE_ROWS_MAX];
static int s_rows_n;
static atomic_int s_editing = 1;
static atomic_int s_reader_up;
static atomic_ulong s_reads, s_bad;

/** @brief The value the editor writes on its i-th edit: "1" on even passes over the rows, unset ("") on odd ones.
 * @param i The edit's index.
 * @return The value. */
static const char* race_value(int i) { return ((i / s_rows_n) & 1) ? "" : "1"; }

/** @brief Edit every live row through its setter, RACE_EDITS times in turn, once the reader has finished a pass.
 *
 * Waiting for the reader keeps the two threads overlapping however the
 * scheduler orders their start, so a loaded host cannot run the edits to
 * completion before the reader reads anything.
 * @param arg Unused.
 * @return NULL. */
static void* race_editor(void* arg) {
    (void)arg;
    while (!atomic_load(&s_reader_up)) sched_yield();
    for (int i = 0; i < RACE_EDITS; i++) {
        knob_desc_t* k = s_rows[i % s_rows_n];
        (void)k->set_str(k, race_value(i));
    }
    atomic_store(&s_editing, 0);
    return NULL;
}

/** @brief Look up every name in the process environment with getenv, as a driver thread does.
 * @return The number of entries walked plus the number getenv found. */
static unsigned long race_walk_environ(void) {
    unsigned long n = 0;
    char name[256];
    for (char** e = environ; *e; e++, n++) {
        const size_t len = strcspn(*e, "=");
        if (len >= sizeof name) continue;
        memcpy(name, *e, len);
        name[len] = '\0';
        if (getenv(name)) n++;
    }
    return n;
}

/** @brief Walk the environment and read every live row's value until the editor finishes, counting reads and values the editor never wrote.
 * @param arg Unused.
 * @return NULL. */
static void* race_reader(void* arg) {
    (void)arg;
    char buf[KNOB_STR_MAX];
    while (atomic_load(&s_editing)) {
        (void)race_walk_environ();
        for (int r = 0; r < s_rows_n; r++) {
            const char* v = op_envrow_get(s_rows[r]->env);
            s_rows[r]->get_str(s_rows[r], buf, sizeof buf);
            const int ok = (!v || !strcmp(v, "1")) && (!strcmp(buf, "1") || !strncmp(buf, "(unset", 6));
            if (!ok) atomic_fetch_add(&s_bad, 1ul);
            atomic_fetch_add(&s_reads, 1ul);
        }
        atomic_store(&s_reader_up, 1);
    }
    return NULL;
}

/** @brief Collect the live env rows, unset their variables but one set empty, publish one as the config stage does, and seed their slots.
 * @return 0, or 1 when no live env row exists or a row reads a value other than its boot one. */
static int race_setup(void) {
    size_t n = 0;
    knob_desc_t* ks = knob_registry(&n);
    for (size_t i = 0; i < n && s_rows_n < RACE_ROWS_MAX; i++) {
        /* An env row's id is its variable's name after OPENPETE_ (ENVROW_LIVE). */
        if (!ks[i].env || ks[i].mut != KNOB_LIVE || ks[i].type != KNOB_STRING || !ks[i].set_str ||
            strncmp(ks[i].env, "OPENPETE_", 9) != 0 || strcmp(ks[i].env + 9, ks[i].id) != 0)
            continue;
        if (!strcmp(ks[i].env, RACE_EMPTY_ROW) || !strcmp(ks[i].env, RACE_PUBLISHED_ROW)) continue;
        unsetenv(ks[i].env);
        s_rows[s_rows_n++] = &ks[i];
    }
    setenv(RACE_EMPTY_ROW, "", 1);
    unsetenv(RACE_PUBLISHED_ROW);
    if (op_envrow_publish(RACE_PUBLISHED_ROW, "cfg") != 0) return fail("the publish found no slot");
    const int seeded = knob_registry_seed_env();
    printf("knob_env_race_test: %d live env rows, %d seeded\n", s_rows_n, seeded);
    if (!s_rows_n) return fail("no live env row");
    const char* cfg = op_envrow_get(RACE_PUBLISHED_ROW);
    if (!cfg || strcmp(cfg, "cfg") || getenv(RACE_PUBLISHED_ROW))
        return fail("the seed replaced the value the config stage published");
    const char* empty = op_envrow_get(RACE_EMPTY_ROW);
    if (!empty || *empty) return fail("a variable set empty at boot does not read \"\" through its row");
    if (op_envrow_get(s_rows[0]->env)) return fail("an unset variable reads non-NULL through its row");
    return 0;
}

/** @brief Check the rows hold the editor's last values and the process environment its boot values.
 * @return 0 when both hold, else 1. */
static int race_after(void) {
    int rc = 0;
    for (int r = 0; r < s_rows_n; r++) {
        const char* want = race_value(((RACE_EDITS - 1 - r) / s_rows_n) * s_rows_n + r);
        const char* v = op_envrow_get(s_rows[r]->env);
        if (*want ? (!v || strcmp(v, want)) : v != NULL) rc |= fail("a row does not hold its last edit");
        if (getenv(s_rows[r]->env)) {
            printf("FAIL: %s: the edit wrote the process environment\n", s_rows[r]->env);
            rc = 1;
        }
    }
    return rc;
}

/** @brief Run the editor and the reader concurrently and check what each saw.
 * @return 0 on success, 1 on a failed check. */
int main(void) {
    if (race_setup()) return 1;
    pthread_t ed, rd;
    pthread_create(&rd, NULL, race_reader, NULL);
    pthread_create(&ed, NULL, race_editor, NULL);
    pthread_join(ed, NULL);
    pthread_join(rd, NULL);
    const unsigned long reads = atomic_load(&s_reads), bad = atomic_load(&s_bad);
    printf("knob_env_race_test: %d edits, %lu reads, %lu bad values\n", RACE_EDITS, reads, bad);
    int rc = race_after();
    if (!reads) rc |= fail("VACUOUS: the reader read nothing while the editor ran");
    if (bad) rc |= fail("the reader saw a value the editor never wrote");
    printf(rc ? "knob_env_race_test: FAILED\n" : "knob_env_race_test: ok\n");
    return rc;
}
