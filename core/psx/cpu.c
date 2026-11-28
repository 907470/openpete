// core/psx/cpu.c - PSX memory map + CPUState callback bindings.
//
// Game-agnostic. Implements the small slice of the PSX bus that the
// recompiled C touches: 2MB main RAM (KSEG0/KSEG1/KUSEG aliases, and its
// mirrors through physical 8 MB), 1KB scratchpad, and unaligned
// LWL/LWR/SWL/SWR helpers. The only I/O
// modelled here is the CD-ROM controller registers, the BIOS ROM
// identification bytes and root counter 2's count; IRQ/GPU/SPU live in
// PsyCross.

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE   /* memfd_create */
#endif
#include "openpete_psx.h"
#include "openpete_env_rows.h"
#include "openpete_cdrom_mmio.h"
#include "openpete_memcard.h"
#include "openpete_log.h"
#include "psx_runtime_internal.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "openpete_thread_roles.h"

#define RAM_SIZE      OPENPETE_PSX_RAM_SIZE
#define SCRATCH_SIZE  OPENPETE_PSX_SCRATCH_SIZE

/* End of the physical window in which main RAM repeats. The BIOS leaves the
 * RAM_SIZE register (0x1F801060) at 0xB88, whose memory-window field (bits
 * 9-11, value 5) decodes physical [0, 8 MB) as RAM; with 2 MB fitted, the
 * chips answer every 2 MB of that window, so physical 0x200000-0x7FFFFF
 * alias RAM at `phys & 0x1FFFFF`. Above it lies no device up to expansion
 * region 1 (0x1F000000). A build may define it as RAM_SIZE to remove the
 * mirror. */
#ifndef OPENPETE_PSX_RAM_MIRROR_END
#define OPENPETE_PSX_RAM_MIRROR_END 0x00800000u
#endif
#define RAM_MIRROR_END OPENPETE_PSX_RAM_MIRROR_END

/** @brief Report whether @p addr is a KUSEG, KSEG0 or KSEG1 address (top three bits 0, 4 or 5).
 *
 * These are the three segments the R3000A maps onto physical memory
 * without translation; the RAM mirror answers only through them. KSEG2
 * (0xC0000000 and up) and KUSEG at 0x20000000 and up reach no RAM.
 * @param addr Guest address.
 * @return Nonzero for KUSEG below 0x20000000, KSEG0 or KSEG1. */
static inline uint32_t ram_alias_segment(uint32_t addr) {
    return (0x31u >> (addr >> 29)) & 1u;
}

/* g_ram is non-static because recompiler-emitted accesses index it
 * directly; host code reaches it through `openpete_psx_get_ram()`.
 * Page-aligned so the sub-tick RAM guard can mprotect it (see
 * openpete_subtick_view.h). */
uint8_t g_ram[RAM_SIZE] __attribute__((aligned(4096)));
static uint8_t g_scratch[SCRATCH_SIZE];

/* --- Present-thread write refusal (OPENPETE_PRESENT_RAM_ASSERT) ----------
 * The present thread runs beside the sim thread and may read the guest RAM
 * a scene was built from, never write it: a store there races the game and
 * reaches gameplay state. Protection is per process, so no mprotect can
 * refuse one thread's stores while the sim thread writes. Under
 * OPENPETE_PRESENT_RAM_ASSERT=1 (Linux) main RAM is instead backed by a
 * memfd mapped twice: read-write at g_ram, the array every other path
 * uses, and read-only at a second address. Every host pointer into main RAM
 * the resolvers hand to a thread whose role mask holds `present`
 * (openpete_thread_roles.h) points into the read-only view, so a load reads
 * the same bytes and a store through it faults; the SIGSEGV handler names
 * the guest address and aborts. Scope: pointers resolved on the present
 * thread through openpete_psx_get_ram, openpete_psx_to_host_span,
 * openpete_psx_to_host_ptr and openpete_psx_to_host_str (and through them
 * openpete_subtick_host_span); a pointer resolved on another thread and
 * handed over is not translated, and the scratchpad is not covered. */
#if defined(__linux__)
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

/* The read-only view, or NULL while the refusal is off. Stored once on the
 * thread that runs openpete_psx_runtime_init, before any thread that reads
 * it exists. */
static _Atomic(uint8_t*) s_ram_ro;
/* Set once the SIGSEGV handler is installed, by the first translation. */
static atomic_int s_ro_handler;
static struct sigaction s_ro_prev_segv;

/** @brief SIGSEGV handler of the present-thread refusal: abort on a store into the read-only view, else chain.
 *
 * Writes the named message with write(2), which is async-signal-safe, then
 * aborts. A fault anywhere else goes to the handler installed before this
 * one, or exits with status 139.
 * @param sig Signal number.
 * @param si Signal info; si_addr is the faulting address.
 * @param uc Signal context, passed on when chaining. */
static void present_ro_segv(int sig, siginfo_t* si, void* uc) {
    const uint8_t* fa = (const uint8_t*)si->si_addr;
    const uint8_t* ro = atomic_load_explicit(&s_ram_ro, memory_order_relaxed);
    if (ro && fa >= ro && fa < ro + RAM_SIZE) {
        static const char hex[] = "0123456789abcdef";
        static const char head[] = "[thread-roles] present thread wrote guest RAM [";
        static const char tail[] = "] through a host pointer; aborting (OPENPETE_PRESENT_RAM_ASSERT=1)\n";
        char addr[8];
        uint32_t a = OPENPETE_PSX_KSEG0_BASE + (uint32_t)(fa - ro);
        for (int i = 7; i >= 0; i--) { addr[i] = hex[a & 0xFu]; a >>= 4; }
        ssize_t w = write(2, head, sizeof head - 1);
        w = write(2, addr, sizeof addr);
        w = write(2, tail, sizeof tail - 1);
        (void)w;
        abort();
    }
    if (s_ro_prev_segv.sa_flags & SA_SIGINFO) s_ro_prev_segv.sa_sigaction(sig, si, uc);
    else if (s_ro_prev_segv.sa_handler != SIG_DFL && s_ro_prev_segv.sa_handler != SIG_IGN)
        s_ro_prev_segv.sa_handler(sig);
    else _exit(139);
}

/** @brief Back main RAM with a memfd mapped read-write at g_ram and read-only elsewhere, under OPENPETE_PRESENT_RAM_ASSERT=1.
 *
 * Runs once, from openpete_psx_runtime_init, before any other thread
 * exists. The current bytes of g_ram are copied into the memfd before the
 * read-write mapping replaces the array's pages at the same address. Any
 * failure leaves the refusal off and logs why. */
static void present_ro_init(void) {
    static OP_ONCE_INT s_read = -1;
    if (op_once_int_get(&s_read) >= 0) return;
    const char* e = op_envrow_get("OPENPETE_PRESENT_RAM_ASSERT");
    if (!op_once_int_fill(&s_read, (e && *e && *e != '0') ? 1 : 0)) return;
    const int fd = memfd_create("openpete-guest-ram", 0);
    if (fd < 0) { OPL_WARN_F("present-ram", "%s", "memfd_create failed: write refusal off"); return; }
    if (ftruncate(fd, RAM_SIZE) != 0 || pwrite(fd, g_ram, RAM_SIZE, 0) != (ssize_t)RAM_SIZE) {
        OPL_WARN_F("present-ram", "%s", "memfd fill failed: write refusal off");
        close(fd);
        return;
    }
    void* ro = mmap(NULL, RAM_SIZE, PROT_READ, MAP_SHARED, fd, 0);
    void* rw = (ro == MAP_FAILED) ? MAP_FAILED
             : mmap(g_ram, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0);
    close(fd);
    if (ro == MAP_FAILED || rw != (void*)g_ram) {
        OPL_ERROR_F("present-ram", "%s", "mapping guest RAM twice failed: write refusal off");
        if (rw == MAP_FAILED) abort();   /* g_ram may be unmapped: no safe continuation */
        return;
    }
    atomic_store_explicit(&s_ram_ro, (uint8_t*)ro, memory_order_release);
    OPL_INFO_F("present-ram", "%s", "write refusal armed: the present thread resolves guest RAM read-only");
}

/** @brief Translate a host pointer into main RAM to the read-only view when the calling thread holds `present`.
 *
 * Installs the SIGSEGV handler on the first translation, after every
 * boot-time handler, so it runs first and chains to them.
 * @param p A host pointer, possibly NULL or outside main RAM.
 * @return p, or its image in the read-only view. */
static uint8_t* present_ro_view(uint8_t* p) {
    uint8_t* const ro = atomic_load_explicit(&s_ram_ro, memory_order_relaxed);
    if (!ro || !p || p < g_ram || p >= g_ram + RAM_SIZE) return p;
    if (!(op_role_mask() & OP_ROLE_BIT_present)) return p;
    int expect = 0;
    if (atomic_compare_exchange_strong(&s_ro_handler, &expect, 1)) {
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = present_ro_segv;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigaction(SIGSEGV, &sa, &s_ro_prev_segv);
    }
    return ro + (p - g_ram);
}
#else
/** @brief Off on this platform: no memfd.
 *
 * Does nothing. */
static void present_ro_init(void) {}
/** @brief Off on this platform: return the pointer unchanged.
 *
 * @param p A host pointer.
 * @return p. */
static uint8_t* present_ro_view(uint8_t* p) { return p; }
#endif

uint8_t* openpete_psx_get_ram(void)     { return present_ro_view(g_ram); }
uint8_t* openpete_psx_get_scratch(void) { return g_scratch; }

/* --- Above-RAM access census (OPENPETE_ARENA_CENSUS) ----------------------
 * Counts accesses whose physical address lies above the 2 MB of main RAM
 * and below expansion region 1 (0x1F000000), reached through the KUSEG,
 * KSEG0 or KSEG1 alias, in three bands, one per guest arena segment
 * (mod_arena.c): the DMA-reachable pool's lower segment
 * [0x00200000, 0x00700000) and upper segment [0x00700000, 0x01000000), and
 * the general pool [0x01000000, 0x1F000000). Kinds: a bus read
 * or write nothing maps (miss), a host span lookup that resolves
 * nothing, a lookup a registered region resolves (span_ptr_far, bus and
 * host together), the host share of those hits, and a lookup the RAM
 * mirror resolves (bus and host together). Counters are relaxed
 * atomics because host span lookups also run off the simulation thread;
 * the first distinct bus-miss word addresses are recorded with no lock, so
 * the list may hold a duplicate. Off unless the variable is set; the
 * report runs at exit (census_report). */
#define CENSUS_LO       0x00200000u
#define CENSUS_UPPER_LO 0x00700000u
#define CENSUS_GEN_LO   0x01000000u
#define CENSUS_HI       0x1F000000u
#define CENSUS_SEEN_MAX 32u

enum { CK_READ_MISS, CK_WRITE_MISS, CK_HOST_MISS, CK_REGION_HIT, CK_HOST_HIT, CK_MIRROR_HIT, CK_KINDS };
enum { CB_LOWER, CB_UPPER, CB_GENERAL, CB_BANDS };
enum { CS_KUSEG, CS_KSEG0, CS_KSEG1, CS_SEGS };

typedef struct {
    uint64_t n[CK_KINDS][CB_BANDS][CS_SEGS];
} census_counts_t;

static int             s_census_on = 0;
static census_counts_t s_census;
static uint32_t        s_census_seen_addr[CENSUS_SEEN_MAX];
static uint8_t         s_census_seen_kind[CENSUS_SEEN_MAX];
static uint64_t        s_census_seen_n[CENSUS_SEEN_MAX];
static uint32_t        s_census_seen_count = 0;

/** @brief Classify an address into a census band and alias segment.
 *
 * @param addr Guest virtual address.
 * @param band Receives CB_LOWER, CB_UPPER or CB_GENERAL.
 * @param seg Receives CS_KUSEG, CS_KSEG0 or CS_KSEG1.
 * @return 1 when the address is a RAM-segment alias above 2 MB and below
 *         0x1F000000, else 0. */
static int census_classify(uint32_t addr, unsigned* band, unsigned* seg) {
    uint32_t top = addr >> 29;
    if (top == 0u) *seg = CS_KUSEG;
    else if (top == 4u) *seg = CS_KSEG0;
    else if (top == 5u) *seg = CS_KSEG1;
    else return 0;
    uint32_t phys = addr & 0x1FFFFFFFu;
    if (phys < CENSUS_LO || phys >= CENSUS_HI) return 0;
    *band = phys < CENSUS_UPPER_LO ? CB_LOWER : (phys < CENSUS_GEN_LO ? CB_UPPER : CB_GENERAL);
    return 1;
}

/** @brief Record the word address of a bus miss in the first-seen list.
 *
 * @param addr Guest address of the access.
 * @param kind CK_READ_MISS or CK_WRITE_MISS. */
static void census_seen(uint32_t addr, unsigned kind) {
    uint32_t word = addr & ~3u;
    uint32_t n = __atomic_load_n(&s_census_seen_count, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; i++) {
        if (s_census_seen_addr[i] == word && s_census_seen_kind[i] == kind) {
            __atomic_fetch_add(&s_census_seen_n[i], 1u, __ATOMIC_RELAXED);
            return;
        }
    }
    if (n >= CENSUS_SEEN_MAX) return;
    s_census_seen_addr[n] = word;
    s_census_seen_kind[n] = (uint8_t)kind;
    s_census_seen_n[n] = 1u;
    __atomic_store_n(&s_census_seen_count, n + 1u, __ATOMIC_RELAXED);
}

/** @brief Count one access of @p kind at @p addr when the census is on and the address is in its range.
 *
 * Out of line and cold: every caller sits on a path main RAM and the
 * scratchpad never take.
 * @param addr Guest address of the access.
 * @param kind One of the CK_ kinds. */
static __attribute__((noinline, cold)) void census_note(uint32_t addr, unsigned kind) {
    unsigned band, seg;
    if (!s_census_on || !census_classify(addr, &band, &seg)) return;
    __atomic_fetch_add(&s_census.n[kind][band][seg], 1u, __ATOMIC_RELAXED);
    if (kind == CK_READ_MISS || kind == CK_WRITE_MISS) census_seen(addr, kind);
}

/* --- Unmapped guest accesses -----------------------------------------------
 * A guest load or store through the KUSEG, KSEG0 or KSEG1 alias whose
 * physical address lies at or above RAM_MIRROR_END and below expansion
 * region 1 (0x1F000000), and that no registered region covers, reaches no
 * device; hardware answers it with a data bus error. The bus reads 0 and
 * drops the store, counts every such access, keeps the first UNMAPPED_KEEP
 * with the guest function last entered (openpete_hang_last_entry), and logs
 * each kept one. Counted on the bus accessors only, never on host lookups. */
#define UNMAPPED_KEEP 8u
static uint64_t                s_unmapped_n = 0;
static openpete_psx_unmapped_t s_unmapped[UNMAPPED_KEEP];
static uint32_t                s_unmapped_kept = 0;
static int                     s_probe_running = 0;   /* the census probe is running: its accesses are not the guest's */

/* The dispatch layer's last guest function entry; absent where no dispatch
 * layer is linked (unit tests), where the record names function 0. */
extern uint32_t openpete_hang_last_entry(void) __attribute__((weak));

/** @brief Count a bus access that reached no device, and keep and log it while fewer than UNMAPPED_KEEP are kept.
 *
 * @param addr Guest address of the access.
 * @param width Access width in bytes.
 * @param write 1 for a store, 0 for a load. */
static __attribute__((noinline, cold)) void unmapped_note(uint32_t addr, unsigned width, int write) {
    const uint32_t phys = addr & 0x1FFFFFFFu;
    if (s_probe_running || !ram_alias_segment(addr) ||
        phys < RAM_MIRROR_END || phys >= 0x1F000000u)
        return;
    __atomic_fetch_add(&s_unmapped_n, 1u, __ATOMIC_RELAXED);
    const uint32_t k = __atomic_load_n(&s_unmapped_kept, __ATOMIC_RELAXED);
    if (k >= UNMAPPED_KEEP) return;
    const uint32_t fn = openpete_hang_last_entry ? openpete_hang_last_entry() : 0u;
    s_unmapped[k].addr = addr;
    s_unmapped[k].func = fn;
    s_unmapped[k].width = (uint8_t)width;
    s_unmapped[k].write = (uint8_t)write;
    __atomic_store_n(&s_unmapped_kept, k + 1u, __ATOMIC_RELEASE);
    OPL_WARN_F("bus", "guest %s of %u byte%s at 0x%08X reached no device (hardware raises a bus error; "
               "the load reads 0, the store is dropped); last guest function entered 0x%08X%s",
               write ? "store" : "load", width, width == 1u ? "" : "s", addr, fn,
               k + 1u == UNMAPPED_KEEP ? "; further ones are counted, not logged" : "");
}

uint64_t openpete_psx_unmapped_accesses(openpete_psx_unmapped_t* first, uint32_t cap, uint32_t* kept) {
    uint32_t k = __atomic_load_n(&s_unmapped_kept, __ATOMIC_ACQUIRE);
    if (k > cap) k = cap;
    for (uint32_t i = 0; i < k && first; i++) first[i] = s_unmapped[i];
    if (kept) *kept = first ? k : 0u;
    return __atomic_load_n(&s_unmapped_n, __ATOMIC_RELAXED);
}

/* --- Mirror site census (OPENPETE_MIRROR_CENSUS) ----------------------------
 * Records every bus access the RAM mirror resolves (physical [RAM_SIZE,
 * RAM_MIRROR_END) with no registered region over it), one row per (guest
 * function last entered, address, width, load or store) with a count, in an
 * open-addressed table of MC_SLOTS rows; an access that finds the table full
 * is counted as dropped. Host lookups the mirror resolves are counted in one
 * total, since they also run off the simulation thread. The function is the
 * hang watchdog's last entry (openpete_hang_last_entry): the function that
 * holds the access, or a callee it called earlier that has returned. Off
 * unless the variable is set and not 0; the report runs at exit to stderr
 * and, when the variable is a path, is appended to that file. */
enum { MA_READ, MA_WRITE, MA_HOST };
#define MC_SLOTS 4096u
typedef struct {
    uint32_t func, addr;
    uint8_t  width, write, used;
    uint64_t n;
} mc_row_t;
static int      s_mc_on = 0;
static mc_row_t s_mc[MC_SLOTS];
static uint64_t s_mc_dropped = 0, s_mc_host = 0;

/** @brief Count one access the RAM mirror resolved in the site census.
 *
 * @param addr Guest address of the access.
 * @param len Access width in bytes.
 * @param kind MA_READ, MA_WRITE or MA_HOST. */
static void mirror_census_note(uint32_t addr, uint32_t len, unsigned kind) {
    if (!s_mc_on || s_probe_running) return;
    if (kind == MA_HOST) { __atomic_fetch_add(&s_mc_host, 1u, __ATOMIC_RELAXED); return; }
    const uint32_t fn = openpete_hang_last_entry ? openpete_hang_last_entry() : 0u;
    const uint8_t wr = kind == MA_WRITE;
    uint32_t h = (addr * 2654435761u) ^ (fn * 40503u) ^ (len << 1) ^ wr;
    for (uint32_t i = 0; i < MC_SLOTS; i++) {
        mc_row_t* r = &s_mc[(h + i) % MC_SLOTS];
        if (!r->used) {
            r->used = 1; r->func = fn; r->addr = addr; r->width = (uint8_t)len; r->write = wr; r->n = 1u;
            return;
        }
        if (r->func == fn && r->addr == addr && r->width == len && r->write == wr) { r->n++; return; }
    }
    s_mc_dropped++;
}

/** @brief Write the mirror site census to @p f: one line per row, then a summary line. */
static void mirror_census_emit(FILE* f) {
    uint64_t rows = 0, bus = 0;
    for (uint32_t i = 0; i < MC_SLOTS; i++) {
        const mc_row_t* r = &s_mc[i];
        if (!r->used) continue;
        rows++; bus += r->n;
        fprintf(f, "[mirror-census] func=0x%08X addr=0x%08X phys=0x%06X ram=0x%06X width=%u %s n=%llu\n",
                r->func, r->addr, r->addr & 0x1FFFFFFFu, r->addr & (RAM_SIZE - 1u), r->width,
                r->write ? "store" : "load", (unsigned long long)r->n);
    }
    fprintf(f, "[mirror-census] summary rows=%llu bus=%llu host=%llu dropped=%llu\n",
            (unsigned long long)rows, (unsigned long long)bus,
            (unsigned long long)__atomic_load_n(&s_mc_host, __ATOMIC_RELAXED),
            (unsigned long long)s_mc_dropped);
}

/** @brief Report the mirror site census at exit to stderr and, when OPENPETE_MIRROR_CENSUS is a path, to that file. */
static void mirror_census_report(void) {
    mirror_census_emit(stderr);
    const char* e = op_envrow_get("OPENPETE_MIRROR_CENSUS");
    if (e && strcmp(e, "1") != 0) {
        FILE* f = fopen(e, "a");
        if (f) { mirror_census_emit(f); fclose(f); }
    }
}

/** @brief Resolve a span above main RAM through the region table, else through the RAM mirror, or NULL.
 *
 * The cold half of span_ptr, kept out of line: its out-parameters are
 * address-taken locals, which inlined into span_ptr would give every bus
 * accessor a stack frame and a stack-protector canary on the main-RAM path.
 * A registered region takes the address first; a span that starts in one
 * and runs past its end is NULL. Otherwise a KUSEG, KSEG0 or KSEG1
 * address whose physical address is below RAM_MIRROR_END is RAM at
 * `phys & (RAM_SIZE - 1)`, the alias the RAM chips answer on hardware; a
 * KSEG2 address is NULL; a span that crosses the end of its 2 MB copy is
 * NULL, as one crossing the top of main RAM is. Hot recompiler-emitted
 * accesses to registered regions bypass this through per-site psxrecomp
 * instruction substitutions.
 * @param addr Guest address whose physical address is at or above RAM_SIZE.
 * @param len Span length in bytes.
 * @param kind MA_READ, MA_WRITE or MA_HOST, for the mirror site census.
 * @return The host pointer when the whole span lies in one region or one RAM copy, else NULL. */
static __attribute__((noinline, cold)) uint8_t* span_ptr_far(uint32_t addr, uint32_t len, unsigned kind) {
    if (psx_runtime_region_count() != 0u) {
        void* host = NULL;
        uint32_t rem = 0;
        if (psx_runtime_resolve_region(addr, &host, &rem)) {
            if (len > rem) return NULL;
            census_note(addr, CK_REGION_HIT);
            return (uint8_t*)host;
        }
    }
    const uint32_t phys = addr & 0x1FFFFFFFu;
    if (!ram_alias_segment(addr) || phys >= RAM_MIRROR_END) return NULL;
    const uint32_t off = phys & (RAM_SIZE - 1u);
    if (len > RAM_SIZE - off) return NULL;
    census_note(addr, CK_MIRROR_HIT);
    mirror_census_note(addr, len, kind);
    return &g_ram[off];
}

/** @brief Resolve a guest address to a host pointer valid for @p len bytes, or NULL.
 *
 * The span [addr, addr + len) must lie inside one host region: main RAM
 * (any segment, and its mirrors below RAM_MIRROR_END), the scratchpad, or
 * one entry of the presentation region table (span_ptr_far). A span that
 * starts inside a region and runs past its end returns NULL rather than a
 * pointer the caller would overrun. The main-RAM and scratchpad tests take
 * no local's address, so the bus accessors that inline this need no stack
 * frame. @p kind (MA_READ, MA_WRITE or MA_HOST) reaches only the cold half. */
static uint8_t* span_ptr(uint32_t addr, uint32_t len, unsigned kind) {
    uint32_t phys = addr & 0x1FFFFFFFu;
    if (phys < RAM_SIZE)
        return (len <= RAM_SIZE - phys) ? &g_ram[phys] : NULL;
    if (phys >= 0x1F800000u && phys - 0x1F800000u < SCRATCH_SIZE) {
        uint32_t off = phys - 0x1F800000u;
        return (len <= SCRATCH_SIZE - off) ? &g_scratch[off] : NULL;
    }
    return span_ptr_far(addr, len, kind);
}

void* openpete_psx_to_host_span(uint32_t addr, uint32_t len) {
    if (addr == 0u) return NULL;
    uint8_t* p = span_ptr(addr, len, MA_HOST);
    if ((addr & 0x1FFFFFFFu) >= RAM_SIZE) census_note(addr, p ? CK_HOST_HIT : CK_HOST_MISS);
    return present_ro_view(p);
}

void* openpete_psx_to_host_ptr(uint32_t addr) {
    return openpete_psx_to_host_span(addr, 1u);
}

/** @brief Resolve a guest address to its host byte and the bytes left in its region, or NULL.
 *
 * The region is main RAM (any segment), the scratchpad, one entry of the
 * presentation region table, or the 2 MB RAM copy a KUSEG, KSEG0 or KSEG1
 * mirror address names, as span_ptr() classifies it.
 * @param addr PSX virtual address.
 * @param room Receives the byte count from @p addr to the region's end. */
static uint8_t* region_room(uint32_t addr, uint32_t* room) {
    uint32_t phys = addr & 0x1FFFFFFFu;
    if (phys < RAM_SIZE) { *room = RAM_SIZE - phys; return &g_ram[phys]; }
    if (phys >= 0x1F800000u && phys - 0x1F800000u < SCRATCH_SIZE) {
        uint32_t off = phys - 0x1F800000u;
        *room = SCRATCH_SIZE - off;
        return &g_scratch[off];
    }
    if (psx_runtime_region_count() != 0u) {
        void* host = NULL;
        uint32_t rem = 0;
        if (psx_runtime_resolve_region(addr, &host, &rem)) { *room = rem; return (uint8_t*)host; }
    }
    if (!ram_alias_segment(addr) || phys >= RAM_MIRROR_END) return NULL;
    *room = RAM_SIZE - (phys & (RAM_SIZE - 1u));
    return &g_ram[phys & (RAM_SIZE - 1u)];
}

const char* openpete_psx_to_host_str(uint32_t addr, uint32_t max, uint32_t* len_out) {
    uint32_t room = 0;
    uint8_t* p = (addr == 0u) ? NULL : region_room(addr, &room);
    if (p == NULL) return NULL;
    const uint32_t scan = (max < room) ? max : room;
    const uint8_t* nul = (const uint8_t*)memchr(p, 0, scan);
    uint32_t len;
    if (nul != NULL) len = (uint32_t)(nul - p);
    else if (max <= room) len = max;
    else return NULL;
    if (len_out != NULL) *len_out = len;
    return (const char*)present_ro_view(p);
}

/** @brief Map a PSX access of @p n bytes to a host pointer for the bus callbacks; NULL when unmapped.
 *
 * Main RAM and the scratchpad resolve under any segment (the top three
 * address bits are dropped); any other address resolves through the
 * registered presentation region table (psx_region.c), else, for a KUSEG,
 * KSEG0 or KSEG1 address below physical RAM_MIRROR_END, to the main-RAM
 * byte it mirrors. An access whose
 * last byte falls past the end of its region (an unaligned word or half
 * at the top of RAM or the scratchpad) is unmapped. Unlike
 * openpete_psx_to_host_ptr(), address 0 maps to RAM offset 0.
 * @param addr Guest address.
 * @param n Access width in bytes.
 * @param kind MA_READ or MA_WRITE, for the mirror site census. */
static uint8_t* mem_ptr(uint32_t addr, uint32_t n, unsigned kind) {
    return span_ptr(addr, n, kind);
}

/* --- Aligned reads/writes (caller is responsible for alignment) ---------- */

/* Root counter 2's current count (0x1F801120), a constant per game. */
static uint16_t s_root_counter2 = 0;
void     openpete_psx_set_root_counter2(uint16_t value) { s_root_counter2 = value; }
static int (*s_root_counter2_reader)(uint16_t* value_out) = NULL;
void     openpete_psx_set_root_counter2_reader(int (*reader)(uint16_t* value_out)) { s_root_counter2_reader = reader; }
uint16_t openpete_psx_root_counter2(void) { return s_root_counter2; }
#define ROOT_COUNTER2_COUNT 0x1F801120u

/** @brief Read an unmapped address: the BIOS ROM window, root counter 2's count, or 0.
 *
 * Root counter 2's count register (0x1F801120) answers the per-game
 * constant, or the count the reader set by
 * openpete_psx_set_root_counter2_reader answers. Otherwise the value composes little-endian from the ROM
 * identification model (psx_bios.c) one byte at a time; when any byte
 * lies outside the ROM window (physical 0x1FC00000..0x1FC7FFFF) the whole
 * read is 0. Out of line so that the address-taken byte it reads into
 * gives no bus accessor a stack frame on the mapped path.
 * @param addr Guest address.
 * @param n Width in bytes (2 or 4).
 * @return The value, zero-extended. */
static __attribute__((noinline, cold)) uint32_t rom_read(uint32_t addr, unsigned n) {
    uint32_t v = 0;
    census_note(addr, CK_READ_MISS);
    unmapped_note(addr, n, 0);
    if ((addr & 0x1FFFFFFFu) == ROOT_COUNTER2_COUNT) {
        uint16_t ref;
        return (s_root_counter2_reader && s_root_counter2_reader(&ref)) ? ref : s_root_counter2;
    }
    for (unsigned i = 0; i < n; i++) {
        uint8_t b;
        if (!openpete_psx_bios_rom_read8((addr + i) & 0x1FFFFFFFu, &b)) return 0;
        v |= (uint32_t)b << (8 * i);
    }
    return v;
}
/** @brief Read a word from the PSX bus; an address with no four mapped bytes reads the ROM model. */
static uint32_t read_word(uint32_t addr) {
    uint8_t* p = mem_ptr(addr, 4u, MA_READ);
    if (!p) return rom_read(addr, 4);
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
/** @brief Write a word to the PSX bus; dropped unless all four bytes map. */
static void write_word(uint32_t addr, uint32_t value) {
    uint8_t* p = mem_ptr(addr, 4u, MA_WRITE);
    if (!p) { census_note(addr, CK_WRITE_MISS); unmapped_note(addr, 4u, 1); return; }
    memcpy(p, &value, 4);
}
/** @brief Read a half from the PSX bus; an address with no two mapped bytes reads the ROM model. */
static uint16_t read_half(uint32_t addr) {
    uint8_t* p = mem_ptr(addr, 2u, MA_READ);
    if (!p) return (uint16_t)rom_read(addr, 2);
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}
/** @brief Write a half to the PSX bus; dropped unless both bytes map. */
static void write_half(uint32_t addr, uint16_t value) {
    uint8_t* p = mem_ptr(addr, 2u, MA_WRITE);
    if (!p) { census_note(addr, CK_WRITE_MISS); unmapped_note(addr, 2u, 1); return; }
    memcpy(p, &value, 2);
}
/** @brief Read one byte no host region maps: a CD-ROM controller register, the BIOS ROM window, or 0.
 *
 * A read of the controller's registers (0x1F801800 to 0x1F801803) goes to
 * the controller model (cdrom_mmio.c), one in the BIOS ROM window to the
 * ROM identification model; every other address reads 0. Out of line so
 * that its address-taken byte gives read_byte no stack frame on the mapped
 * path.
 * @param addr Guest address.
 * @return The byte. */
static __attribute__((noinline, cold)) uint8_t read_byte_unmapped(uint32_t addr) {
    uint8_t v;
    census_note(addr, CK_READ_MISS);
    unmapped_note(addr, 1u, 0);
    if (((addr & 0x1FFFFFFFu) & ~3u) == 0x1F801800u && openpete_cdrom_mmio_read8(addr & 0x1FFFFFFFu, &v)) return v;
    if (openpete_psx_bios_rom_read8(addr & 0x1FFFFFFFu, &v)) return v;
    return 0u;
}
/** @brief Read one byte from the PSX bus; main RAM, the scratchpad and the region table resolve through mem_ptr(), the rest through read_byte_unmapped. */
static uint8_t read_byte(uint32_t addr) {
    uint8_t* p = mem_ptr(addr, 1u, MA_READ);
    if (p) return *p;
    return read_byte_unmapped(addr);
}
/** @brief Write one byte to the PSX bus; an unmapped CD-ROM register byte goes to the controller model. */
static void write_byte(uint32_t addr, uint8_t value) {
    uint8_t* p = mem_ptr(addr, 1u, MA_WRITE);
    if (p) { *p = value; return; }
    census_note(addr, CK_WRITE_MISS);
    unmapped_note(addr, 1u, 1);
    if (((addr & 0x1FFFFFFFu) & ~3u) == 0x1F801800u) (void)openpete_cdrom_mmio_write8(addr & 0x1FFFFFFFu, value);
}

/* --- Unaligned LWL/LWR/SWL/SWR --------------------------------------------
 * PSX is little-endian. The standard MIPS unaligned-load patterns:
 *   LWL/LWR pair builds a misaligned 32-bit word from two aligned reads.
 * We implement on top of read_word so segment/MMIO routing stays unified. */

/** @brief Execute LWL: merge the high-order bytes of an unaligned word into @p rt.
 *
 * Little-endian R3000 semantics (psx-spx, "CPU Load/Store Opcodes"): LWL
 * and SWL shift by (3 - (addr & 3)) * 8, LWR and SWR by (addr & 3) * 8.
 * The byte at @p addr and those below it down to the aligned word's start
 * replace the top bytes of @p rt, so the unaligned-load idiom `lwr 0(s); lwl 3(s)`
 * assembles the word at every alignment, including func_80022A2C's
 * shaded-moby vertex loop over a 3-byte stride.
 * @return The merged register value. */
static uint32_t do_lwl(uint32_t addr, uint32_t rt) {
    uint32_t aligned = addr & ~3u;
    uint32_t word    = read_word(aligned);
    uint32_t shift   = (3u - (addr & 3u)) * 8u;
    uint32_t mask    = 0xFFFFFFFFu << shift;
    return (rt & ~mask) | (word << shift);
}
/** @brief Execute LWR: merge the low-order bytes of an unaligned word into @p rt.
 *
 * The bytes from @p addr up to the aligned word's end replace the low
 * bytes of @p rt, shifted down by (addr & 3) * 8; the rest of @p rt stays.
 * @return The merged register value. */
static uint32_t do_lwr(uint32_t addr, uint32_t rt) {
    uint32_t aligned = addr & ~3u;
    uint32_t word    = read_word(aligned);
    uint32_t shift   = (addr & 3u) * 8u;
    uint32_t mask    = 0xFFFFFFFFu >> shift;
    return (rt & ~mask) | (word >> shift);
}
/** @brief Execute SWL: store the high-order bytes of @p rt up to @p addr's byte.
 *
 * Reads the aligned word, replaces its bytes from the word start through
 * @p addr with the top bytes of @p rt (shifted down by (3 - (addr & 3)) * 8),
 * and writes it back through write_word. */
static void do_swl(uint32_t addr, uint32_t rt) {
    uint32_t aligned = addr & ~3u;
    uint32_t existing = read_word(aligned);
    uint32_t shift   = (3u - (addr & 3u)) * 8u;
    uint32_t mask    = 0xFFFFFFFFu >> shift;
    write_word(aligned, (existing & ~mask) | (rt >> shift));
}
/** @brief Execute SWR: store the low-order bytes of @p rt from @p addr's byte.
 *
 * Reads the aligned word, replaces its bytes from @p addr through the word
 * end with @p rt shifted up by (addr & 3) * 8, and writes it back through
 * write_word. */
static void do_swr(uint32_t addr, uint32_t rt) {
    uint32_t aligned = addr & ~3u;
    uint32_t existing = read_word(aligned);
    uint32_t shift   = (addr & 3u) * 8u;
    uint32_t mask    = 0xFFFFFFFFu << shift;
    write_word(aligned, (existing & ~mask) | (rt << shift));
}

/* --- Above-RAM census report ---------------------------------------------- */

static const char* const k_census_kind[CK_KINDS] = {
    "read_miss", "write_miss", "host_miss", "region_hit", "host_hit", "mirror_hit"
};
static const char* const k_census_band[CB_BANDS] = {
    "dma_lower", "dma_upper", "general"
};

/* The exit probe's two pools: the DMA-reachable pool, probed in its upper
 * segment (the segment its first block registers), and the general pool. */
enum { CP_DMA, CP_GENERAL, CP_POOLS };
static const struct { const char* name; uint32_t base; unsigned band; } k_census_probe[CP_POOLS] = {
    { "dma",     0x00700000u, CB_UPPER },
    { "general", 0x01000000u, CB_GENERAL },
};

/** @brief Sum one kind of one band over the three alias segments.
 *
 * @param c Counts to read.
 * @param kind One of the CK_ kinds.
 * @param band One of the CB_ bands.
 * @return The total. */
static uint64_t census_sum(const census_counts_t* c, unsigned kind, unsigned band) {
    return c->n[kind][band][CS_KUSEG] + c->n[kind][band][CS_KSEG0] + c->n[kind][band][CS_KSEG1];
}

/** @brief Write the census report to @p f.
 *
 * One line per band with each kind as total(kuseg/kseg0/kseg1), one line
 * per recorded bus-miss word address, the probe line, and a summary line
 * whose game_miss counts bus reads and writes nothing mapped in every band,
 * whose arena_ counts sum every band, and whose mirror_hit counts the
 * lookups the RAM mirror resolved.
 * @param f Destination stream.
 * @param c Counts taken before the probe.
 * @param probe Count deltas each pool's probe produced in its band, summed over segments.
 * @param control The probe verdict text per pool. */
static void census_emit(FILE* f, const census_counts_t* c,
                        const uint64_t probe[CP_POOLS][CK_KINDS],
                        const char* const control[CP_POOLS]) {
    uint64_t game_miss = 0;
    for (unsigned b = 0; b < CB_BANDS; b++) {
        fprintf(f, "[arena-census] band=%s", k_census_band[b]);
        for (unsigned k = 0; k < CK_KINDS; k++) {
            const uint64_t* s = c->n[k][b];
            fprintf(f, " %s=%llu(%llu/%llu/%llu)", k_census_kind[k],
                    (unsigned long long)census_sum(c, k, b), (unsigned long long)s[CS_KUSEG],
                    (unsigned long long)s[CS_KSEG0], (unsigned long long)s[CS_KSEG1]);
        }
        fputc('\n', f);
        game_miss += census_sum(c, CK_READ_MISS, b) + census_sum(c, CK_WRITE_MISS, b);
    }
    uint32_t seen = __atomic_load_n(&s_census_seen_count, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < seen; i++)
        fprintf(f, "[arena-census] addr=0x%08X kind=%s n=%llu\n", s_census_seen_addr[i],
                k_census_kind[s_census_seen_kind[i]], (unsigned long long)s_census_seen_n[i]);
    for (unsigned p = 0; p < CP_POOLS; p++)
        fprintf(f, "[arena-census] probe pool=%s read_miss=+%llu write_miss=+%llu "
                   "host_miss=+%llu region_hit=+%llu host_hit=+%llu mirror_hit=+%llu control=%s\n",
                k_census_probe[p].name,
                (unsigned long long)probe[p][CK_READ_MISS], (unsigned long long)probe[p][CK_WRITE_MISS],
                (unsigned long long)probe[p][CK_HOST_MISS], (unsigned long long)probe[p][CK_REGION_HIT],
                (unsigned long long)probe[p][CK_HOST_HIT], (unsigned long long)probe[p][CK_MIRROR_HIT],
                control[p]);
    uint64_t hit = 0, host_hit = 0, mirror_hit = 0;
    for (unsigned b = 0; b < CB_BANDS; b++) {
        hit += census_sum(c, CK_REGION_HIT, b);
        host_hit += census_sum(c, CK_HOST_HIT, b);
        mirror_hit += census_sum(c, CK_MIRROR_HIT, b);
    }
    const int pass = strncmp(control[CP_DMA], "PASS", 4) == 0 &&
                     strncmp(control[CP_GENERAL], "PASS", 4) == 0;
    fprintf(f, "[arena-census] summary game_miss=%llu arena_miss=%llu arena_region_hit=%llu "
               "arena_host_hit=%llu mirror_hit=%llu control=%s dma=%s general=%s\n",
            (unsigned long long)game_miss, (unsigned long long)game_miss,
            (unsigned long long)hit, (unsigned long long)host_hit, (unsigned long long)mirror_hit,
            pass ? "PASS" : "FAIL", control[CP_DMA], control[CP_GENERAL]);
}

/** @brief Run the probe control on one pool and return its verdict.
 *
 * Reads the pool's first words through the KUSEG, KSEG0 and KSEG1
 * aliases, rewrites one word with the value it holds (no byte changes;
 * dropped when nothing maps it) and makes one host span lookup. With
 * the pool unregistered and above the RAM mirror the probe must add 4 read
 * misses, 1 write miss and 1 host miss in its band; with it registered, 6
 * region hits (4 reads, 1 write, 1 host) of which 1 host hit; unregistered
 * inside the RAM mirror, 6 mirror hits of which 1 host hit. Anything else
 * is FAIL. The probe's accesses are not counted as unmapped guest accesses
 * or in the mirror site census.
 * @param p CP_DMA or CP_GENERAL.
 * @param delta Receives the count deltas in the pool's band, summed over segments.
 * @return "PASS(unregistered)", "PASS(registered)", "PASS(mirror)" or "FAIL". */
static const char* census_probe(unsigned p, uint64_t delta[CK_KINDS]) {
    const uint32_t b = k_census_probe[p].base;
    const unsigned band = k_census_probe[p].band;
    census_counts_t before = s_census;
    s_probe_running = 1;
    (void)read_word(b);
    (void)read_word(OPENPETE_PSX_KSEG0_BASE | (b + 4u));
    (void)read_word(OPENPETE_PSX_KSEG1_BASE | (b + 8u));
    write_word(OPENPETE_PSX_KSEG0_BASE | (b + 12u), read_word(OPENPETE_PSX_KSEG0_BASE | (b + 12u)));
    (void)openpete_psx_to_host_span(OPENPETE_PSX_KSEG0_BASE | (b + 16u), 4u);
    s_probe_running = 0;
    for (unsigned k = 0; k < CK_KINDS; k++)
        delta[k] = census_sum(&s_census, k, band) - census_sum(&before, k, band);
    const int none = delta[CK_REGION_HIT] == 0u && delta[CK_MIRROR_HIT] == 0u;
    const int miss = delta[CK_READ_MISS] == 4u && delta[CK_WRITE_MISS] == 1u &&
                     delta[CK_HOST_MISS] == 1u && none;
    const int hit = delta[CK_REGION_HIT] == 6u && delta[CK_HOST_HIT] == 1u &&
                    delta[CK_READ_MISS] == 0u && delta[CK_WRITE_MISS] == 0u && delta[CK_MIRROR_HIT] == 0u;
    const int mirror = delta[CK_MIRROR_HIT] == 6u && delta[CK_HOST_HIT] == 1u &&
                       delta[CK_READ_MISS] == 0u && delta[CK_WRITE_MISS] == 0u && delta[CK_REGION_HIT] == 0u;
    return miss ? "PASS(unregistered)" : hit ? "PASS(registered)" : mirror ? "PASS(mirror)" : "FAIL";
}

/** @brief Report the census at exit after a probe control in each pool.
 *
 * Snapshots the counts, then runs census_probe on the DMA-reachable pool
 * and the general pool. The report goes to stderr and, when
 * OPENPETE_ARENA_CENSUS is a path rather than 1, is appended to that file. */
static void census_report(void) {
    OP_ROLE_ASSERT(sim);
    census_counts_t before = s_census;
    uint64_t probe[CP_POOLS][CK_KINDS];
    const char* control[CP_POOLS];
    for (unsigned p = 0; p < CP_POOLS; p++) control[p] = census_probe(p, probe[p]);
    census_emit(stderr, &before, probe, control);
    const char* e = op_envrow_get("OPENPETE_ARENA_CENSUS");
    if (e && strcmp(e, "1") != 0) {
        FILE* f = fopen(e, "a");
        if (f) { census_emit(f, &before, probe, control); fclose(f); }
    }
}

/** @brief Turn the above-RAM census on when OPENPETE_ARENA_CENSUS is set and not 0, and the mirror site census when OPENPETE_MIRROR_CENSUS is, once per process. */
static void census_init(void) {
    static int armed = 0;
    if (armed) return;
    armed = 1;
    const char* m = op_envrow_get("OPENPETE_MIRROR_CENSUS");
    if (m && *m && *m != '0') {
        s_mc_on = 1;
        atexit(mirror_census_report);
    }
    const char* e = op_envrow_get("OPENPETE_ARENA_CENSUS");
    if (!e || !*e || *e == '0') return;
    s_census_on = 1;
    atexit(census_report);
}

/* --- Public API ---------------------------------------------------------- */

void openpete_psx_runtime_init(CPUState* cpu) {
    census_init();
    present_ro_init();
    memset(cpu, 0, sizeof(*cpu));
    memset(g_ram, 0, sizeof(g_ram));
    memset(g_scratch, 0, sizeof(g_scratch));
    cpu->read_word  = read_word;
    cpu->write_word = write_word;
    cpu->read_half  = read_half;
    cpu->write_half = write_half;
    cpu->read_byte  = read_byte;
    cpu->write_byte = write_byte;
    cpu->lwl        = do_lwl;
    cpu->lwr        = do_lwr;
    cpu->swl        = do_swl;
    cpu->swr        = do_swr;
}

void openpete_psx_load(uint32_t addr, const uint8_t* data, uint32_t size) {
    uint32_t avail = 0;
    uint8_t* p = region_room(addr, &avail);
    if (!p) {
        OPL_ERROR_F("boot", "psx_load: unmapped target addr=0x%08X size=%u", addr, size);
        return;
    }
    /* size may straddle the end of its region; clamp on the host side. */
    if (size > avail) {
        OPL_WARN_F("boot", "psx_load: clamped %u->%u bytes at 0x%08X", size, avail, addr);
        size = avail;
    }
    memcpy(p, data, size);
}
