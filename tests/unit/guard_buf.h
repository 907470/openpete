/* tests/unit/guard_buf.h - a test buffer whose last byte abuts an
 * inaccessible page, so a read one byte past the end faults (SIGSEGV)
 * without a sanitizer. POSIX only (mmap, mprotect). */
#ifndef OPENPETE_TESTS_GUARD_BUF_H
#define OPENPETE_TESTS_GUARD_BUF_H

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

/** @brief Copy bytes into a mapping that ends at a PROT_NONE page.
 *
 * The mapping is never unmapped; a test makes a handful.
 * @param src The bytes.
 * @param n Their count.
 * @return The copy, whose byte n is the first byte of the guard page; NULL
 *         when the mapping fails. */
static inline void* guard_buf(const void* src, size_t n) {
    const size_t pg = (size_t)sysconf(_SC_PAGESIZE);
    const size_t body = (n + pg - 1) / pg * pg;
    uint8_t* m = (uint8_t*)mmap(NULL, body + pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == (uint8_t*)MAP_FAILED) return NULL;
    if (mprotect(m + body, pg, PROT_NONE) != 0) return NULL;
    uint8_t* out = m + body - n;
    memcpy(out, src, n);
    return out;
}

/** @brief Run one case in a child process, so a fault fails that case and the rest still run.
 *
 * @param name The case, for the FAIL line.
 * @param fn The case: returns 0 on pass.
 * @return 0 when the child exited 0, 1 when it failed or died on a signal (logged). */
static inline int guard_run(const char* name, int (*fn)(void)) {
    fflush(NULL);
    const pid_t pid = fork();
    if (pid == 0) _exit(fn() ? 1 : 0);
    int st = 0;
    if (pid < 0 || waitpid(pid, &st, 0) != pid) { fprintf(stderr, "FAIL %s: fork\n", name); return 1; }
    if (WIFSIGNALED(st)) { fprintf(stderr, "FAIL %s: signal %d\n", name, WTERMSIG(st)); return 1; }
    if (WEXITSTATUS(st) != 0) { fprintf(stderr, "FAIL %s\n", name); return 1; }
    return 0;
}

#endif
