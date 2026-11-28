/* tests/unit/bk2_movie_bounds_test.c - the .bk2 readers
 * (core/record/bk2_movie.c) against crafted entries: an Input Log ending in
 * a lone '|' with no newline, placed so its last byte abuts an
 * inaccessible page; an Input Groups.txt row count past INT_MAX and a last
 * row with no newline; a Header.txt LoadDelay past INT_MAX and one ending
 * the entry with no newline. Each is read within its bytes: the log parses,
 * the overflowing group count refuses the movie, an overflowing LoadDelay
 * reads as absent. One child process per case. */

#include "bk2_movie.h"
#include "miniz.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "guard_buf.h"

#define ROW "|    1,...|  128,  128,  128,  128,.....S...X.......|"

/** @brief An Input Log whose final line is a lone '|' at the end of the entry. */
static int case_lone_pipe(void) {
    static const char log[] = "[Input]\n" ROW "\n|";
    const char* g = (const char*)guard_buf(log, sizeof log - 1);
    bk2_movie_t m;
    if (!g || bk2_movie_parse_log(g, sizeof log - 1, &m) != 0) return 1;
    const int ok = m.frame_count == 2 && m.frames[1].buttons == 0xFFFF;
    bk2_movie_free(&m);
    return !ok;
}

/** @brief Write a .bk2 holding the given Header.txt and, when non-NULL, Input Groups.txt; two input rows.
 * @param path Receives the file's path (a mkstemp template).
 * @param hdr Header.txt text.
 * @param groups Input Groups.txt text, or NULL for none.
 * @return 0 on success. */
static int write_bk2(char* path, const char* hdr, const char* groups) {
    static const char log[] = "[Input]\n" ROW "\n" ROW "\n[/Input]\n";
    const int fd = mkstemp(path);
    if (fd < 0) return -1;
    close(fd);
    mz_zip_archive z;
    memset(&z, 0, sizeof z);
    int ok = mz_zip_writer_init_file(&z, path, 0) &&
             mz_zip_writer_add_mem(&z, "Input Log.txt", log, sizeof log - 1, MZ_DEFAULT_COMPRESSION) &&
             mz_zip_writer_add_mem(&z, "Header.txt", hdr, strlen(hdr), MZ_DEFAULT_COMPRESSION);
    if (ok && groups)
        ok = mz_zip_writer_add_mem(&z, "Input Groups.txt", groups, strlen(groups), MZ_DEFAULT_COMPRESSION);
    ok = ok && mz_zip_writer_finalize_archive(&z);
    mz_zip_writer_end(&z);
    return ok ? 0 : -1;
}

/** @brief Load a crafted movie and remove its file.
 * @param hdr Header.txt text.
 * @param groups Input Groups.txt text, or NULL.
 * @param m Receives the movie.
 * @return bk2_movie_load's result, -2 when the file could not be written. */
static int load(const char* hdr, const char* groups, bk2_movie_t* m) {
    const char* tmp = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof path, "%s/bk2-bounds-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    const int w = write_bk2(path, hdr, groups);
    const int r = w == 0 ? bk2_movie_load(path, m) : -2;
    remove(path);
    return r;
}

/** @brief Group counts 99999999999999999999 and 3 over two rows: atoi reads the first as -1, so the sum matched. */
static int case_group_overflow(void) {
    bk2_movie_t m;
    const int r = load("OpenpeteFeedKey consume\n", "99999999999999999999\n3\n", &m);
    if (r == 0) { fprintf(stderr, "group overflow accepted: group 0 rows %d\n", m.group_rows[0]); bk2_movie_free(&m); }
    return r != -1;
}

/** @brief Group counts 1 and 1 with no newline after the last: the movie loads with two groups. */
static int case_group_tail(void) {
    bk2_movie_t m;
    if (load("OpenpeteFeedKey consume\n", "1\n1", &m) != 0) return 1;
    const int ok = m.group_count == 2 && m.group_rows[1] == 1;
    bk2_movie_free(&m);
    return !ok;
}

/** @brief LoadDelay 99999999999: past INT_MAX, read as absent (0) rather than truncated. */
static int case_delay_overflow(void) {
    bk2_movie_t m;
    if (load("LoadDelay 99999999999\n", NULL, &m) != 0) return 1;
    const int ok = m.load_delay == 0;
    if (!ok) fprintf(stderr, "load delay %d\n", m.load_delay);
    bk2_movie_free(&m);
    return !ok;
}

/** @brief LoadDelay 66 ending the entry with no newline reads 66. */
static int case_delay_tail(void) {
    bk2_movie_t m;
    if (load("LoadDelay 66", NULL, &m) != 0) return 1;
    const int ok = m.load_delay == 66;
    bk2_movie_free(&m);
    return !ok;
}

int main(void) {
    int fail = 0;
    fail |= guard_run("lone '|' at the log's end", case_lone_pipe);
    fail |= guard_run("group count past INT_MAX", case_group_overflow);
    fail |= guard_run("last group with no newline", case_group_tail);
    fail |= guard_run("LoadDelay past INT_MAX", case_delay_overflow);
    fail |= guard_run("LoadDelay with no newline", case_delay_tail);
    if (fail) return 1;
    printf("PASS bk2_movie_bounds_test\n");
    return 0;
}
