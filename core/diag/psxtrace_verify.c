/* core/diag/psxtrace_verify.c - consumer for the .psxtrace v2 oracle. */

#include "openpete_psxtrace.h"
#include "openpete_env_rows.h"
#include "openpete_cdrom_mmio.h"
#include "openpete_log.h"
#include "openpete_memcard.h"
#include "openpete_psx.h"

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>
extern SDL_AtomicInt openpete_vbl;
extern SDL_AtomicInt openpete_vbl_device;

/* Provided by run.c (gameplay_hash_compute_ex). Mirrors the Lua dumper's
 * scripts/openpete_state_hash.lua so the value-equality check is
 * meaningful. */
extern uint64_t gameplay_hash_compute_ex(uint64_t* out_per_region);

#define PSXTRACE_VERSION        2u
#define PSXTRACE_FRMR_MAGIC     0x524D5246u  /* 'FRMR' */
#define PSXTRACE_FLAG_ZSTD       0x1u
#define PSXTRACE_FLAG_HAS_RAM    0x2u
#define PSXTRACE_FLAG_TABLE_HASH 0x4u
#define PSXTRACE_FLAG_SCM_HASH   0x8u
#define PSXTRACE_FLAG_VBL_STAMP  0x10u
#define PSXTRACE_FLAG_ANCHOR_TICK 0x20u   /* pad1 = CPU ticks from the stamped VBLANK to the hit */
#define PSXTRACE_FLAGS_KNOWN     (PSXTRACE_FLAG_ZSTD | PSXTRACE_FLAG_HAS_RAM | \
                                  PSXTRACE_FLAG_TABLE_HASH | PSXTRACE_FLAG_SCM_HASH | \
                                  PSXTRACE_FLAG_VBL_STAMP | PSXTRACE_FLAG_ANCHOR_TICK)

/** @brief Read four bytes from fp as a little-endian u32 into *out.
 *
 * @return 0 on success; -1 on a short read, leaving *out unchanged. */
static int read_u32_le(FILE* fp, uint32_t* out) {
    uint8_t b[4];
    if (fread(b, 1, 4, fp) != 4) return -1;
    *out = (uint32_t)b[0]
         | ((uint32_t)b[1] <<  8)
         | ((uint32_t)b[2] << 16)
         | ((uint32_t)b[3] << 24);
    return 0;
}

/** @brief Read eight bytes from fp as a little-endian u64 into *out, low word first.
 *
 * @return 0 on success; -1 on a short read, leaving *out unchanged. */
static int read_u64_le(FILE* fp, uint64_t* out) {
    uint32_t lo = 0, hi = 0;
    if (read_u32_le(fp, &lo) || read_u32_le(fp, &hi)) return -1;
    *out = ((uint64_t)hi << 32) | (uint64_t)lo;
    return 0;
}

/* ---- GTE hash row ----------------------------------------------------------
 * The openpete half of the capture's `<trace>.gte` recorder: the same read
 * view, fold and written-register rule, one interval per record, compared
 * row by row. Intervals are keyed on the record index, never on a VBL
 * count, since openpete reaches some records one VBL behind the reference. */

int openpete_gte_hash_on = 0;

#define GTE_HASH_FNV_OFFSET 0xCBF29CE484222325ULL
#define GTE_HASH_FNV_PRIME  0x100000001B3ULL
#define GTE_HASH_NO_REC     0xFFFFFFFFu

typedef struct {
    uint32_t ops;
    uint64_t hash, written, residue;
} gte_hash_row_t;

static struct {
    gte_hash_row_t* rows;      /* the reference's rows, by record index */
    uint8_t*        have;      /* 1 where the sidecar carries the row */
    uint32_t        row_count;
    uint64_t        h, written;
    uint32_t        ops;
    uint32_t        last[64];  /* read view after the previous op */
    uint32_t        open_rec;  /* record whose anchor opened the interval */
    int             open_ok;   /* that record was compared (not in a load window) */
    uint64_t        compared, mismatches, ops_hashed, ref_ops, skipped;
    uint64_t        mism_ops, mism_hash, mism_written;
    uint64_t        events, carries;  /* mismatches counted once per event; carries folded */
    int64_t         prev_ops_rec;     /* last compared record whose op counts differed */
    int64_t         new_event_rec;    /* first event not on the row's ratchet list */
    int64_t         first_mismatch;
    gte_hash_row_t  first_ref, first_op;
    FILE*           out;       /* OPENPETE_GTE_HASH_OUT: openpete's own rows */
    FILE*           dump;      /* OPENPETE_GTE_HASH_DUMP=LO-HI:PATH */
    uint32_t        dump_lo, dump_hi;
    int             poke;      /* OPENPETE_GTE_HASH_POKE=REC:REG:XOR */
    uint32_t        poke_rec, poke_reg, poke_xor;
    int             poke_pending;
} s_gh = { .open_rec = GTE_HASH_NO_REC, .prev_ops_rec = -1, .new_event_rec = -1, .first_mismatch = -1 };

/** @brief Sign-extend the low 16 bits of a register word to 32 bits. */
static uint32_t gte_sx16(uint32_t w) { return (uint32_t)(int32_t)(int16_t)(uint16_t)w; }

/** @brief Return the count of leading bits equal to bit 31 (LZCR from LZCS); 32 for 0 and 0xFFFFFFFF. */
static uint32_t gte_leading_bits(uint32_t v) {
    const uint32_t x = (v & (UINT32_C(1) << 31)) ? ~v : v;
    uint32_t n = 0;
    while (n < 32u && !(x & ((UINT32_C(1) << 31) >> n))) n++;
    return n;
}

/** @brief Return one ORGB colour field from an IR register word: clamp(IR >> 7, 0, 0x1F). */
static uint32_t gte_orgb_field(uint32_t ir) {
    const int32_t c = (int32_t)gte_sx16(ir) >> 7;
    return (uint32_t)(c < 0 ? 0 : (c > 0x1F ? 0x1F : c));
}

/** @brief Compute the hardware read view (the mfc2/cfc2 value) of all 64 GTE registers from their stored words.
 *
 * Index 0-31 are data, 32-63 control. Sign-extended 16 bits: data 1, 3, 5
 * (VZ0-2), 8-11 (IR0-3), control 4, 12, 20 (RT33, L33, LR33), 26 (H), 27
 * (DQA), 29, 30 (ZSF3/4). Zero-extended 16 bits: data 7 (OTZ), 16-19
 * (SZ0-3). Data 15 (SXYP) reads data 14; data 28 and 29 read ORGB from
 * IR1-3; data 31 reads the leading-bit count of data 30; control 31 (FLAG)
 * reads bits 30-12 with bit 31 the OR of bits 30-23 and 18-13. Every other
 * register, data 23 (RES1) included, reads its stored word. The capture's
 * recorder applies the same function to DuckStation's register file.
 * @param d Stored data registers.
 * @param c Stored control registers.
 * @param v Receives the 64 read values. */
static void gte_read_view(const uint32_t d[32], const uint32_t c[32], uint32_t v[64]) {
    static const int k_sext[] = {1, 3, 5, 8, 9, 10, 11, 32 + 4, 32 + 12, 32 + 20, 32 + 26, 32 + 27, 32 + 29, 32 + 30};
    static const int k_zext[] = {7, 16, 17, 18, 19};
    memcpy(v, d, 32 * sizeof(uint32_t));
    memcpy(v + 32, c, 32 * sizeof(uint32_t));
    for (size_t i = 0; i < sizeof(k_sext) / sizeof(k_sext[0]); i++) v[k_sext[i]] = gte_sx16(v[k_sext[i]]);
    for (size_t i = 0; i < sizeof(k_zext) / sizeof(k_zext[0]); i++) v[k_zext[i]] &= 0xFFFFu;
    v[15] = d[14];
    v[28] = v[29] = gte_orgb_field(d[9]) | (gte_orgb_field(d[10]) << 5) | (gte_orgb_field(d[11]) << 10);
    v[31] = gte_leading_bits(d[30]);
    v[63] = (c[31] & 0x7FFFF000u) | ((c[31] & 0x7F87E000u) ? (UINT32_C(1) << 31) : 0u);
}

/** @brief Fold one 32-bit word into an FNV-1a-64 state (one xor, one multiply per word). */
static uint64_t gte_fold(uint64_t h, uint32_t w) { return (h ^ w) * GTE_HASH_FNV_PRIME; }

void openpete_gte_hash_op(uint32_t cmd, uint32_t pc,
                          const uint32_t pre_data[32], const uint32_t pre_ctrl[32],
                          const uint32_t post_data[32], const uint32_t post_ctrl[32]) {
    uint32_t pre[64], post[64];
    /* The generated call passes the 25-bit command field; the fold and the
     * dump take the instruction word as executed (COP2, CO bit set). */
    cmd = (cmd & 0x01FFFFFFu) | 0x4A000000u;
    gte_read_view(pre_data, pre_ctrl, pre);
    gte_read_view(post_data, post_ctrl, post);
    for (uint32_t i = 0; i < 64; i++)
        if (pre[i] != s_gh.last[i] || post[i] != pre[i]) s_gh.written |= 1ull << i;
    memcpy(s_gh.last, post, sizeof(post));
    if (s_gh.open_rec == GTE_HASH_NO_REC) return;
    if (s_gh.dump && s_gh.open_rec >= s_gh.dump_lo && s_gh.open_rec <= s_gh.dump_hi) {
        /* Same row layout as the capture's <trace>.gtedump; post is the
         * unmasked read view. */
        const uint32_t head[5] = {s_gh.open_rec, pc, cmd, (uint32_t)s_gh.written, (uint32_t)(s_gh.written >> 32)};
        fwrite(head, 4, 5, s_gh.dump);
        fwrite(pre, 4, 64, s_gh.dump);
        fwrite(post, 4, 64, s_gh.dump);
    }
    /* Negative control: one post-op register of the interval's first op is
     * corrupted in the fold only; guest state is untouched. */
    for (uint32_t i = 0; i < 64; i++)
        if (!(s_gh.written & (1ull << i))) post[i] = 0u;
    if (s_gh.poke_pending) {
        post[s_gh.poke_reg] ^= s_gh.poke_xor;
        s_gh.poke_pending = 0;
    }
    uint64_t h = gte_fold(s_gh.h, cmd);
    for (uint32_t i = 0; i < 64; i++)
        h = gte_fold(h, post[i]);
    s_gh.h = h;
    s_gh.ops++;
}

/** @brief Load the reference's `<trace>.gte` rows into s_gh, indexed by record.
 *
 * A row is `rec ops hash written residue vbl` (hex for the three 64-bit
 * fields); `#` lines are comments.
 * @param path The sidecar's path.
 * @param records The trace's record count; rows at or past it are ignored.
 * @return The number of rows loaded, or -1 when the file cannot be read. */
static long gte_hash_load(const char* path, uint32_t records) {
    FILE* fp = fopen(path, "r");
    if (!fp) return -1;
    s_gh.row_count = records;
    s_gh.rows = (gte_hash_row_t*)calloc(records ? records : 1u, sizeof(gte_hash_row_t));
    s_gh.have = (uint8_t*)calloc(records ? records : 1u, 1);
    long n = 0;
    char line[256];
    while (s_gh.rows && s_gh.have && fgets(line, sizeof(line), fp)) {
        unsigned rec = 0, ops = 0;
        unsigned long long h = 0, w = 0, r = 0;
        if (line[0] == '#' || sscanf(line, "%u %u %llx %llx %llx", &rec, &ops, &h, &w, &r) != 5) continue;
        if (rec >= records) continue;
        s_gh.rows[rec] = (gte_hash_row_t){ops, h, w, r};
        s_gh.have[rec] = 1;
        n++;
    }
    fclose(fp);
    return n;
}

/** @brief Parse the optional OPENPETE_GTE_HASH_OUT, _DUMP and _POKE knobs into s_gh. */
static void gte_hash_parse_knobs(void) {
    const char* e = op_envrow_get("OPENPETE_GTE_HASH_OUT");
    if (e && *e) {
        s_gh.out = fopen(e, "w");
        if (s_gh.out) fprintf(s_gh.out, "# psxtrace-gte 1 fold=fnv1a64-u32 view=read\n# rec ops hash written residue vbl\n");
    }
    e = op_envrow_get("OPENPETE_GTE_HASH_DUMP");
    char dpath[512];
    unsigned lo = 0, hi = 0;
    if (e && *e && sscanf(e, "%u-%u:%511s", &lo, &hi, dpath) == 3) {
        s_gh.dump = fopen(dpath, "wb");
        s_gh.dump_lo = lo;
        s_gh.dump_hi = hi;
    }
    e = op_envrow_get("OPENPETE_GTE_HASH_POKE");
    unsigned rec = 0, reg = 0, x = 0;
    if (e && *e && sscanf(e, "%u:%u:%i", &rec, &reg, (int*)&x) == 3 && reg < 64u && x != 0u) {
        s_gh.poke = 1;
        s_gh.poke_rec = rec;
        s_gh.poke_reg = reg;
        s_gh.poke_xor = x;
    }
}

/** @brief Arm the GTE hash row for a trace when OPENPETE_GTE_HASH=1 and its `.gte` sidecar loads.
 * @param path The golden trace's path.
 * @param records The trace's record count. */
static void gte_hash_open(const char* path, uint32_t records) {
    const char* e = op_envrow_get("OPENPETE_GTE_HASH");
    if (!(e && strcmp(e, "1") == 0)) return;
    char side[1024];
    snprintf(side, sizeof(side), "%s.gte", path);
    const long n = gte_hash_load(side, records);
    if (n < 0) {
        OPL_ERROR_F("psxtrace", "gte: OPENPETE_GTE_HASH=1 but %s is unreadable; row off", side);
        return;
    }
    gte_hash_parse_knobs();
    openpete_gte_hash_on = 1;
    OPL_INFO_F("psxtrace", "gte: %ld reference rows from %s%s", n, side,
               s_gh.poke ? " (negative control armed)" : "");
}

/** @brief Compare openpete's closed interval with the reference's row for record rec, count the result and hold an event to the ratchet.
 *
 * A mismatch is one event unless openpete_ratchet_gte_carry calls it the
 * carry of the previous record's op-count mismatch: a hash-only row
 * directly after an op-count row differs only by the LZCS/LZCR words the
 * differing op count left behind, and is folded into that event. Each
 * event is logged with its record and looked up in the row's ratchet
 * list; the first one not listed is kept in s_gh.new_event_rec.
 * @param rec Index of the record whose interval closed. */
static void gte_hash_compare(uint32_t rec) {
    if (rec >= s_gh.row_count || !s_gh.have[rec]) { s_gh.skipped++; return; }
    const gte_hash_row_t ref = s_gh.rows[rec];
    const gte_hash_row_t op = {s_gh.ops, s_gh.h, s_gh.written, 0};
    s_gh.compared++;
    s_gh.ops_hashed += op.ops;
    s_gh.ref_ops += ref.ops;
    const int d_ops = ref.ops != op.ops, d_hash = ref.hash != op.hash, d_w = ref.written != op.written;
    s_gh.mism_ops += (uint64_t)d_ops;
    s_gh.mism_hash += (uint64_t)d_hash;
    s_gh.mism_written += (uint64_t)d_w;
    const int prev_ops = s_gh.prev_ops_rec >= 0 && (uint32_t)s_gh.prev_ops_rec + 1u == rec;
    s_gh.prev_ops_rec = d_ops ? (int64_t)rec : -1;
    if (!(d_ops || d_hash || d_w)) return;
    s_gh.mismatches++;
    if (openpete_ratchet_gte_carry(prev_ops, d_ops, d_hash, d_w)) {
        s_gh.carries++;
        OPL_INFO_F("psxtrace", "gte carry: record %u (hash only after the op-count event at %u; one event)",
                   rec, rec - 1u);
    } else {
        s_gh.events++;
        const int listed = openpete_ratchet_note(OPENPETE_RATCHET_GTE, rec, NULL);
        OPL_INFO_F("psxtrace", "gte event: record %u ops ref=%u op=%u%s%s%s", rec, ref.ops, op.ops,
                   d_hash ? " hash" : "", d_w ? " written" : "", listed ? "" : " NOT IN RATCHET");
        if (!listed && s_gh.new_event_rec == -1) s_gh.new_event_rec = rec;
    }
    if (s_gh.first_mismatch < 0) {
        s_gh.first_mismatch = rec;
        s_gh.first_ref = ref;
        s_gh.first_op = op;
    }
}

/** @brief Write openpete's closed interval as a `.gte` row to OPENPETE_GTE_HASH_OUT. */
static void gte_hash_write_out(uint32_t rec, uint32_t vbl) {
    uint64_t residue = GTE_HASH_FNV_OFFSET;
    for (uint32_t i = 0; i < 64; i++)
        if (!(s_gh.written & (1ull << i))) residue = gte_fold(gte_fold(residue, i), s_gh.last[i]);
    fprintf(s_gh.out, "%u %u %016llx %016llx %016llx %u\n", rec, s_gh.ops, (unsigned long long)s_gh.h,
            (unsigned long long)s_gh.written, (unsigned long long)residue, vbl);
}

/** @brief Close the interval opened at the previous record, compare it when both ends were compared records, and open the next.
 *
 * Called once per consumed record. An interval is compared only when it
 * runs from record k to record k+1 with both records compared; one cut by
 * a load window or a re-alignment skip is counted as skipped.
 * @param rec Index of the record being consumed.
 * @param comparable 1 when this record is compared, 0 inside a load window.
 * @param vbl openpete's VBL count at the hit, written to the out file. */
static void gte_hash_on_record(uint32_t rec, int comparable, uint32_t vbl) {
    static uint32_t s_open_vbl;
    if (!openpete_gte_hash_on) return;
    if (s_gh.open_rec != GTE_HASH_NO_REC) {
        if (s_gh.out) gte_hash_write_out(s_gh.open_rec, s_open_vbl);
        if (rec == s_gh.open_rec + 1u && s_gh.open_ok && comparable) gte_hash_compare(s_gh.open_rec);
        else s_gh.skipped++;
    }
    s_gh.h = GTE_HASH_FNV_OFFSET;
    s_gh.ops = 0;
    s_gh.open_rec = rec;
    s_gh.open_ok = comparable;
    s_open_vbl = vbl;
    s_gh.poke_pending = s_gh.poke && rec == s_gh.poke_rec;
}

/** @brief Log the GTE hash row's summary line; does nothing when the row is off. */
static void gte_hash_summary(void) {
    if (!openpete_gte_hash_on) return;
    char first[160] = "-";
    if (s_gh.first_mismatch >= 0)
        snprintf(first, sizeof(first), "%lld (ops ref=%u op=%u hash ref=%016llx op=%016llx written ref=%016llx op=%016llx)",
                 (long long)s_gh.first_mismatch, s_gh.first_ref.ops, s_gh.first_op.ops,
                 (unsigned long long)s_gh.first_ref.hash, (unsigned long long)s_gh.first_op.hash,
                 (unsigned long long)s_gh.first_ref.written, (unsigned long long)s_gh.first_op.written);
    OPL_INFO_F("psxtrace",
               "gte: records=%llu mismatches=%llu events=%llu carries=%llu ops_hashed=%llu ref_ops=%llu skipped=%llu "
               "mism_ops=%llu mism_hash=%llu mism_written=%llu first_mismatch=%s",
               (unsigned long long)s_gh.compared, (unsigned long long)s_gh.mismatches,
               (unsigned long long)s_gh.events, (unsigned long long)s_gh.carries,
               (unsigned long long)s_gh.ops_hashed, (unsigned long long)s_gh.ref_ops,
               (unsigned long long)s_gh.skipped, (unsigned long long)s_gh.mism_ops,
               (unsigned long long)s_gh.mism_hash, (unsigned long long)s_gh.mism_written, first);
    if (s_gh.out) { fclose(s_gh.out); s_gh.out = NULL; }
    if (s_gh.dump) { fclose(s_gh.dump); s_gh.dump = NULL; }
}

/** @brief Refuse a VBL-stamped golden whose schedule sidecars did not all load.
 *
 * Every DuckStation-fork capture stamps each record's VBLANK
 * (PSXTRACE_FLAG_VBL_STAMP), and every capture recipe records the
 * `.vsync`, `.loads` and `.srand` sidecars with it. Without them the replay
 * runs under openpete's own VBL, read and seed timing and diverges at the
 * first load, a verdict that reads as an engine defect; a golden copied
 * without its sidecars is refused here instead. OPENPETE_PSXTRACE_UNSCHEDULED=1
 * verifies such a golden unscheduled on purpose.
 * @param path Path of the golden trace.
 * @param has_vbl_stamps Nonzero when the trace header carries VBL stamps.
 * @return 1 when the run must be refused, else 0. */
static int psxtrace_schedule_missing(const char* path, int has_vbl_stamps) {
    static const char* const k_ext[3] = { ".vsync", ".loads", ".srand" };
    const unsigned loaded = openpete_sched_core_loaded();
    if (!has_vbl_stamps || loaded == 7u) return 0;
    const char* un = op_envrow_get("OPENPETE_PSXTRACE_UNSCHEDULED");
    char missing[64] = "";
    for (unsigned i = 0; i < 3u; i++) {
        if (loaded & (1u << i)) continue;
        if (missing[0]) strcat(missing, " ");
        strcat(missing, k_ext[i]);
    }
    if (un && strcmp(un, "1") == 0) {
        OPL_WARN_F("psxtrace", "%s: schedule sidecars %s not loaded; verifying without them "
                   "(OPENPETE_PSXTRACE_UNSCHEDULED=1)", path, missing);
        return 0;
    }
    OPL_ERROR_F("psxtrace", "golden %s: schedule sidecars missing or unreadable: %s "
                "(unscheduled, the replay diverges at the first load); copy every %s.* file "
                "with the golden, or set OPENPETE_PSXTRACE_UNSCHEDULED=1 to verify unscheduled",
                path, missing, path);
    return 1;
}

/** @brief Load the reference's schedule beside the golden and set the VBL policy from what loaded.
 *
 * The sidecars beside the golden are the reference's schedule (the CD MMIO
 * rows and the openpete_sched_open() inputs); under it openpete's VBLs are
 * the reference's, so the per-record delta compare is exact unless
 * OPENPETE_PSXTRACE_VBL_POLICY=log. A VBL-stamped golden whose `.vsync`,
 * `.loads` or `.srand` did not load is refused (psxtrace_schedule_missing).
 * @param t Trace being opened, with its header read.
 * @param path Path of the golden trace.
 * @return 0 when the trace may be verified, -1 when it is refused. */
static int psxtrace_open_schedule(openpete_psxtrace_t* t, const char* path) {
    (void)openpete_cdrom_mmio_open(path);
    if (openpete_sched_open(path) && t->has_vbl_stamps) {
        const char* vp = op_envrow_get("OPENPETE_PSXTRACE_VBL_POLICY");
        if (!(vp && strcmp(vp, "log") == 0)) t->vbl_policy_exact = 1;
    }
    if (psxtrace_schedule_missing(path, t->has_vbl_stamps)) return -1;
    if (t->vbl_policy_exact && !t->has_vbl_stamps) {
        OPL_ERROR_F("psxtrace", "%s: OPENPETE_PSXTRACE_VBL_POLICY=exact but the trace "
                    "carries no VBL stamps - recapture", path);
        return -1;
    }
    return 0;
}

/** @brief Read every record's VBL stamp (pad2) and, under header flag bit 5, its anchor tick (pad1) ahead, and give them to the schedule.
 *
 * The reference's VBLANK at each anchor hit is charged before that
 * record's hash, and a card transfer the reference had in flight at an
 * anchor is stepped to that anchor's tick. Hash-only traces have
 * fixed-size records; the file position is left anywhere.
 * @param t Trace being opened, with its header read.
 * @param save File offset of the first record. */
static void read_ahead_stamps(openpete_psxtrace_t* t, long save) {
    const long rec_size = 5 * 4 + 8 + 8 * (long)t->region_count;
    const uint32_t cap = t->frame_count ? t->frame_count : 1u;
    t->stamps = (uint32_t*)calloc(cap, sizeof(uint32_t));
    if (!t->stamps) return;
    if (t->flags & PSXTRACE_FLAG_ANCHOR_TICK) t->anchor_ticks = (uint32_t*)calloc(cap, sizeof(uint32_t));
    uint32_t n = 0;
    for (; n < t->frame_count; n++) {
        uint32_t m, f, p1, p2;
        if (fseek(t->fp, save + rec_size * (long)n, SEEK_SET) != 0) break;
        if (read_u32_le(t->fp, &m) || m != PSXTRACE_FRMR_MAGIC || read_u32_le(t->fp, &f) ||
            read_u32_le(t->fp, &p1) || read_u32_le(t->fp, &p2)) break;
        t->stamps[n] = p2;
        if (t->anchor_ticks) t->anchor_ticks[n] = p1;
    }
    t->stamp_count = n;
    openpete_sched_set_stamps(t->stamps, n);
    if (t->anchor_ticks) openpete_sched_set_anchor_ticks(t->anchor_ticks, n);
}

int openpete_psxtrace_open(openpete_psxtrace_t* t, const char* path) {
    memset(t, 0, sizeof(*t));
    t->path = path;
    t->first_divergent_region = -1;
    t->first_strict_divergent_region = -1;
    t->hard_fail_region = -1;
    /* CD-load transient tolerance window (ticks). Largest legitimate
     * level-load burst observed in the 20k demo is ~310 ticks; default
     * 600 leaves ~2x headroom while still catching a permanent leak. */
    t->heal_window = 600u;
    {
        const char* hw = op_envrow_get("OPENPETE_PSXTRACE_HEAL_WINDOW");
        if (hw && *hw) {
            unsigned long v = strtoul(hw, NULL, 0);
            if (v > 0) t->heal_window = (uint32_t)v;
        }
    }
    for (uint32_t i = 0; i < OPENPETE_PSXTRACE_MAX_REGIONS; i++)
        t->transient_open_frame[i] = -1;
    {
        const char* vp = op_envrow_get("OPENPETE_PSXTRACE_VBL_POLICY");
        if (vp && strcmp(vp, "exact") == 0) t->vbl_policy_exact = 1;
        else if (vp && *vp && strcmp(vp, "log") != 0) {
            OPL_ERROR_F("psxtrace", "OPENPETE_PSXTRACE_VBL_POLICY=%s: wanted exact or log", vp);
            return -1;
        }
    }
    t->fp = fopen(path, "rb");
    if (!t->fp) {
        OPL_ERROR_F("psxtrace", "open %s failed: %s", path, strerror(errno));
        return -1;
    }
    uint8_t magic[8];
    if (fread(magic, 1, 8, t->fp) != 8 ||
        memcmp(magic, "PSXTRACE", 8) != 0) {
        OPL_ERROR_F("psxtrace", "%s: bad magic", path);
        goto fail;
    }
    uint32_t ram_size = 0, names_len = 0, reserved = 0;
    if (read_u32_le(t->fp, &t->version)      ||
        read_u32_le(t->fp, &t->frame_count)  ||
        read_u32_le(t->fp, &ram_size)        ||
        read_u32_le(t->fp, &t->flags)        ||
        read_u32_le(t->fp, &t->region_count) ||
        read_u32_le(t->fp, &names_len)       ||
        read_u32_le(t->fp, &reserved)) {
        OPL_ERROR_F("psxtrace", "%s: short header", path);
        goto fail;
    }
    if (t->version != PSXTRACE_VERSION) {
        OPL_ERROR_F("psxtrace",
                    "%s: unsupported version %u (wanted %u - rebuild trace)",
                    path, t->version, PSXTRACE_VERSION);
        goto fail;
    }
    if (ram_size != OPENPETE_PSX_RAM_SIZE) {
        OPL_ERROR_F("psxtrace", "%s: unexpected ram_size 0x%x",
                    path, ram_size);
        goto fail;
    }
    if (t->region_count == 0) {
        OPL_ERROR_F("psxtrace", "%s: region_count 0 - a trace over no regions verifies nothing",
                    path);
        goto fail;
    }
    if (t->region_count > OPENPETE_PSXTRACE_MAX_REGIONS) {
        OPL_ERROR_F("psxtrace", "%s: region_count %u > max %u",
                    path, t->region_count, OPENPETE_PSXTRACE_MAX_REGIONS);
        goto fail;
    }
    if (t->flags & ~PSXTRACE_FLAGS_KNOWN) {
        OPL_ERROR_F("psxtrace",
                    "%s: header flags 0x%x carry bits this reader does not "
                    "know (0x%x); its header blocks would misalign the records",
                    path, t->flags, t->flags & ~PSXTRACE_FLAGS_KNOWN);
        goto fail;
    }
    /* Read and parse names blob. */
    if (names_len > 0) {
        uint8_t* blob = (uint8_t*)malloc(names_len);
        if (!blob) goto fail;
        if (fread(blob, 1, names_len, t->fp) != names_len) {
            free(blob);
            OPL_ERROR_F("psxtrace", "%s: truncated names blob", path);
            goto fail;
        }
        uint32_t i = 0;
        for (uint32_t r = 0; r < t->region_count; r++) {
            if (i >= names_len) { free(blob); goto fail; }
            uint8_t nlen = blob[i++];
            if (i + nlen > names_len) { free(blob); goto fail; }
            uint32_t copy = nlen;
            if (copy >= OPENPETE_PSXTRACE_REGION_NAME_MAX) {
                copy = OPENPETE_PSXTRACE_REGION_NAME_MAX - 1u;
            }
            memcpy(t->region_names[r], blob + i, copy);
            t->region_names[r][copy] = 0;
            /* A name the buffer cannot hold whole cannot be compared whole. */
            if (copy != nlen) {
                free(blob);
                OPL_ERROR_F("psxtrace", "%s: region %u name is %u bytes, max %u",
                            path, r, nlen, OPENPETE_PSXTRACE_REGION_NAME_MAX - 1u);
                goto fail;
            }
            i += nlen;
        }
        free(blob);
    }
    /* Header blocks follow the names blob in flag-bit order. */
    if (t->flags & PSXTRACE_FLAG_TABLE_HASH) {
        uint32_t lo, hi;
        if (read_u32_le(t->fp, &lo) || read_u32_le(t->fp, &hi)) {
            OPL_ERROR_F("psxtrace", "%s: truncated table-hash block", path);
            goto fail;
        }
        t->table_hash = ((uint64_t)hi << 32) | lo;
    }
    if (t->flags & PSXTRACE_FLAG_SCM_HASH) {
        uint8_t n;
        if (fread(&n, 1, 1, t->fp) != 1) {
            OPL_ERROR_F("psxtrace", "%s: truncated scm-hash block", path);
            goto fail;
        }
        char tmp[256];
        if (fread(tmp, 1, n, t->fp) != n) {
            OPL_ERROR_F("psxtrace", "%s: truncated scm-hash block", path);
            goto fail;
        }
        uint32_t copy = n < sizeof(t->scm_hash) - 1u ? n : (uint32_t)sizeof(t->scm_hash) - 1u;
        memcpy(t->scm_hash, tmp, copy);
        t->scm_hash[copy] = 0;
    }
    t->has_vbl_stamps = !!(t->flags & PSXTRACE_FLAG_VBL_STAMP);
    if (psxtrace_open_schedule(t, path) != 0) goto fail;
    if (t->flags & PSXTRACE_FLAG_HAS_RAM) {
        if (t->flags & PSXTRACE_FLAG_ZSTD) {
            OPL_ERROR_F("psxtrace",
                        "%s: zstd RAM payloads not yet supported in C reader",
                        path);
            goto fail;
        }
        t->ram_buf = (uint8_t*)malloc(OPENPETE_PSX_RAM_SIZE);
        if (!t->ram_buf) goto fail;
    }
    /* Sanity: openpete's region count must match the trace's, otherwise
     * the per-region hash columns won't line up. */
    if ((uint32_t)openpete_state_region_count != t->region_count) {
        OPL_ERROR_F("psxtrace",
                    "%s: trace region_count=%u but openpete has %zu - "
                    "manifest mismatch (rebuild trace from same manifest)",
                    path, t->region_count, openpete_state_region_count);
        goto fail;
    }
    /* Row order and names must be the registered table's: a hash column
     * compared under another row's name is a wrong verdict, not a
     * divergence. */
    for (uint32_t r = 0; r < t->region_count; r++) {
        const char* want = openpete_state_regions[r].name ? openpete_state_regions[r].name : "";
        if (strcmp(t->region_names[r], want) != 0) {
            OPL_ERROR_F("psxtrace",
                        "%s: region %u is \"%s\" in the trace but \"%s\" in the "
                        "registered table - manifest differs from capture",
                        path, r, t->region_names[r], want);
            goto fail;
        }
    }
    /* Same names with edited geometry (start/length/mask) would fail at
     * record 0 in that row, indistinguishable from a game divergence; the
     * table hash separates the two. */
    if (!(t->flags & PSXTRACE_FLAG_TABLE_HASH)) {
        OPL_ERROR_F("psxtrace",
                    "%s: no table-hash block (captured before the module "
                    "read its table from the manifest) - recapture",
                    path);
        goto fail;
    }
    if (t->table_hash != openpete_state_regions_table_hash) {
        OPL_ERROR_F("psxtrace",
                    "%s: table hash 0x%016llx but the registered table is "
                    "0x%016llx - manifest differs from capture",
                    path, (unsigned long long)t->table_hash,
                    (unsigned long long)openpete_state_regions_table_hash);
        goto fail;
    }
    /* Peek the first record's pc field so callers can use it as the
     * dispatch-anchor default (the trace was captured at hits of this
     * PC; openpete should advance() at the same PC for epoch parity).
     * Layout: u32 magic + u32 frame_no + u32 pad1 + u32 pad2 + u32 pc.
     * Read pc, then rewind so read_records sees the record intact. */
    long save = ftell(t->fp);
    uint32_t peek_magic, peek_frame, peek_p1, peek_p2, peek_pc;
    if (read_u32_le(t->fp, &peek_magic) == 0 &&
        peek_magic == PSXTRACE_FRMR_MAGIC &&
        read_u32_le(t->fp, &peek_frame) == 0 &&
        read_u32_le(t->fp, &peek_p1)    == 0 &&
        read_u32_le(t->fp, &peek_p2)    == 0 &&
        read_u32_le(t->fp, &peek_pc)    == 0) {
        t->inferred_anchor_pc = peek_pc;
    }
    if (t->has_vbl_stamps && !(t->flags & PSXTRACE_FLAG_HAS_RAM) && save >= 0) read_ahead_stamps(t, save);
    if (save >= 0) fseek(t->fp, save, SEEK_SET);
    if (openpete_ratchet_load(op_envrow_get("OPENPETE_PSXTRACE_RATCHET"), op_envrow_get("OPENPETE_PSXTRACE_RATCHET_KEY")) != 0)
        goto fail;
    gte_hash_open(path, t->frame_count);
    OPL_INFO_F("psxtrace",
               "opened %s: v%u frames=%u regions=%u flags=0x%x has_ram=%d "
               "anchor_pc=0x%08X table=0x%016llx build=%s",
               path, t->version, t->frame_count, t->region_count,
               t->flags, !!(t->flags & PSXTRACE_FLAG_HAS_RAM),
               t->inferred_anchor_pc, (unsigned long long)t->table_hash,
               t->scm_hash[0] ? t->scm_hash : "-");
    return 0;
fail:
    if (t->fp) { fclose(t->fp); t->fp = NULL; }
    free(t->ram_buf);
    t->ram_buf = NULL;
    return -1;
}

/** @brief Latch a hard failure for an event the row's ratchet list does not hold, logging what and where.
 *
 * @param t The trace.
 * @param rec Record index of the event.
 * @param region Region index of a gameplay burst, else -1.
 * @param reason "ratchet-gte", "ratchet-vbl" or "ratchet-burst". */
static void ratchet_fail(openpete_psxtrace_t* t, uint32_t rec, int32_t region, const char* reason) {
    OPL_ERROR_F("psxtrace", "%s: record %u%s%s%s is not in the row's ratchet list", reason, rec,
                region >= 0 ? " region " : "", region >= 0 ? t->region_names[region] : "",
                region >= 0 ? " (burst outside a load span)" : "");
    if (t->hard_failed) return;
    t->hard_failed      = 1;
    t->hard_fail_frame  = rec;
    t->hard_fail_region = region;
    t->hard_fail_reason = reason;
}

/** @brief Hold a GTE event the last gte_hash_on_record found unlisted to the ratchet, once.
 *
 * @param t The trace. */
static void gte_ratchet_check(openpete_psxtrace_t* t) {
    if (s_gh.new_event_rec < 0) return;
    ratchet_fail(t, (uint32_t)s_gh.new_event_rec, -1, "ratchet-gte");
    s_gh.new_event_rec = -2;   /* latched; later unlisted events are logged only */
}

int openpete_psxtrace_skip_to(openpete_psxtrace_t* t, uint32_t rec) {
    if (!t->fp || (t->flags & PSXTRACE_FLAG_HAS_RAM)) return -1;
    const long rec_size = 5 * 4 + 8 + 8 * (long)t->region_count;
    while (t->records_consumed < rec && t->records_consumed < t->frame_count) {
        if (fseek(t->fp, rec_size, SEEK_CUR) != 0) return -1;
        /* The delta compare resumes from the skipped-to record's stamp. */
        if (t->stamps && t->records_consumed < t->stamp_count)
            t->prev_trace_vbl = t->stamps[t->records_consumed];
        t->records_consumed++;
        t->records_skipped++;
    }
    return 0;
}

/** @brief Write one OPENPETE_PSXTRACE_WORDS row: the record, the VBL and the guest words the knob names.
 *
 * OPENPETE_PSXTRACE_WORDS=HEX:N:PATH writes `rec vbl w0 .. wN-1` (signed
 * decimal) for every compared record, read where the record is hashed, in
 * the layout of the reference's <trace>.words (regtest -psxtrace-words), so
 * a harness compares a value (Spyro's position) record by record. Records
 * inside a load window are not compared and get no row. Reads guest RAM
 * only.
 * @param rec The record's index.
 * @param vbl openpete's VBL count at the record. */
static void psxtrace_words_row(uint32_t rec, uint32_t vbl) {
    static int s_parsed = 0;
    static FILE* s_fp = NULL;
    static unsigned s_addr = 0, s_n = 0;
    if (!s_parsed) {
        s_parsed = 1;
        const char* e = op_envrow_get("OPENPETE_PSXTRACE_WORDS");
        char path[512];
        if (e && *e && sscanf(e, "%x:%u:%511s", &s_addr, &s_n, path) == 3 && s_n > 0 && s_n <= 64
            && (s_addr & 3u) == 0) {
            s_fp = fopen(path, "w");
            if (s_fp) fprintf(s_fp, "psxtrace-words 1 build=openpete addr=0x%08X count=%u\n# rec vbl word...\n", s_addr, s_n);
            OPL_INFO_F("psxtrace", "words: 0x%08X x%u -> %s%s", s_addr, s_n, path, s_fp ? "" : " (open failed)");
        } else if (e && *e) {
            OPL_ERROR_F("psxtrace", "OPENPETE_PSXTRACE_WORDS: expected HEX:N:PATH (N 1-64, word-aligned), got %s", e);
        }
    }
    if (!s_fp) return;
    const uint8_t* ram = openpete_psx_get_ram();
    fprintf(s_fp, "%u %u", rec, vbl);
    for (unsigned i = 0; i < s_n; i++) {
        int32_t w;
        memcpy(&w, ram + ((s_addr + 4u * i) & (OPENPETE_PSX_RAM_SIZE - 1u)), 4);
        fprintf(s_fp, " %d", w);
    }
    fputc('\n', s_fp);
    fflush(s_fp);
}

/** @brief Compare one record's VBL delta with openpete's: histograms, the VBL event ratchet, the schedule's deficit, and the exact policy.
 *
 * Under the schedule a VBL the reference spent inside a tick's work is
 * charged by openpete at the next wait, so openpete reaches that record
 * one VBL behind and the next record one ahead: a deficit that opens and
 * closes within two records. A deficit that grows negative (openpete
 * ahead) or persists is a desync, a hard failure under the exact policy.
 * The record where the deficit leaves 0 is one VBL event, held to the
 * row's ratchet list.
 * @param t The trace.
 * @param frame_no The record's index.
 * @param d_trace The reference's VBLs since the previous record.
 * @param d_op openpete's VBLs since the previous record. */
static void vbl_delta_compare(openpete_psxtrace_t* t, uint32_t frame_no, int64_t d_trace, int64_t d_op) {
    const int bt = (d_trace < 0) ? 16 : (d_trace > 16 ? 16 : (int)d_trace);
    const int bo = (d_op < 0)    ? 16 : (d_op > 16 ? 16 : (int)d_op);
    t->vbl_hist_trace[bt]++;
    t->vbl_hist_op[bo]++;
    int sched_ok = 0;
    if (openpete_ratchet_vbl_event(openpete_sched_active(), t->vbl_deficit, d_trace, d_op)) {
        t->vbl_events++;
        const int listed = openpete_ratchet_note(OPENPETE_RATCHET_VBL, frame_no, NULL);
        OPL_INFO_F("psxtrace", "vbl event: record %u reference %lld openpete %lld%s", frame_no,
                   (long long)d_trace, (long long)d_op, listed ? "" : " NOT IN RATCHET");
        if (!listed) ratchet_fail(t, frame_no, -1, "ratchet-vbl");
    }
    if (openpete_sched_active()) {
        t->vbl_deficit += d_trace - d_op;
        if (t->vbl_deficit == 0) t->vbl_deficit_records = 0;
        else t->vbl_deficit_records++;
        sched_ok = (t->vbl_deficit >= 0 && t->vbl_deficit_records <= 2);
        if (d_trace != d_op && t->vbl_deficit > 0) t->vbl_long_frames++;
    }
    if (d_trace != d_op) {
        if (t->vbl_delta_mismatches == 0) {
            t->first_vbl_mismatch_frame = frame_no;
            t->first_vbl_mismatch_trace = (int32_t)d_trace;
            t->first_vbl_mismatch_op    = (int32_t)d_op;
        }
        t->vbl_delta_mismatches++;
        if (t->vbl_policy_exact && !sched_ok && !t->hard_failed) {
            t->hard_failed      = 1;
            t->hard_fail_frame  = frame_no;
            t->hard_fail_region = -1;
            t->hard_fail_reason = "vbl-delta";
            OPL_ERROR_F("psxtrace",
                        "record %u: VBL delta %lld on the reference, %lld in openpete",
                        frame_no, (long long)d_trace, (long long)d_op);
        }
    }
}

/** @brief Open a burst in a tolerated region and classify a cd_load_transient one by the load span.
 *
 * A neutral (gameplay_neutral, host_precision) burst is only opened. A
 * cd_load_transient burst opening inside a load span is a load burst and
 * holds the span open until it heals; one opening outside is a gameplay
 * burst, counted per region, logged, and failed by the ratchet unless the
 * row's list holds it.
 * @param t The trace.
 * @param r Region index.
 * @param frame_no The record the burst opens at.
 * @param neutral Nonzero for a gameplay_neutral or host_precision region.
 * @param in_span Nonzero when the record lies inside a load span. */
static void transient_burst_open(openpete_psxtrace_t* t, uint32_t r, uint32_t frame_no, int neutral, int in_span) {
    t->transient_open_frame[r] = (int64_t)frame_no;
    if (neutral) return;
    t->transient_is_load[r] = (uint8_t)(in_span != 0);
    if (in_span) {
        t->load_bursts_open++;
        return;
    }
    t->gameplay_bursts++;
    t->per_region_gameplay_bursts[r]++;
    const int listed = openpete_ratchet_note(OPENPETE_RATCHET_BURST, frame_no, t->region_names[r]);
    OPL_INFO_F("psxtrace", "gameplay burst: region=%u (%s) opened at record %u outside a load span%s", r,
               t->region_names[r], frame_no, listed ? "" : " NOT IN RATCHET");
    if (!listed) ratchet_fail(t, frame_no, (int32_t)r, "ratchet-burst");
}

/** @brief Close a tolerated region's burst at the record it re-converged on and count it by its class.
 *
 * A neutral row's burst is tolerated by its class (bounded only by its
 * diverge_baseline), a cd_load_transient row's by the heal window; a load
 * burst is counted as an absorbed CD-load transient and releases its hold
 * on the load span, a gameplay burst is logged apart, so the CD-load count
 * measures the load tolerance alone.
 * @param t The trace.
 * @param r Region index.
 * @param frame_no The first record the region matched again.
 * @param neutral Nonzero for a gameplay_neutral or host_precision region. */
static void transient_burst_heal(openpete_psxtrace_t* t, uint32_t r, uint32_t frame_no, int neutral) {
    const int64_t start = t->transient_open_frame[r];
    const long long len = (long long)((int64_t)frame_no - start);
    t->transient_open_frame[r] = -1;
    if (neutral) {
        t->neutral_bursts++;
        OPL_INFO_F("psxtrace", "%s burst: region=%u (%s) ticks %lld..%u (len=%lld)",
                   openpete_state_regions[r].host_precision ? "host_precision" : "gameplay_neutral",
                   r, t->region_names[r], (long long)start, frame_no - 1u, len);
        return;
    }
    if (!t->transient_is_load[r]) {
        OPL_INFO_F("psxtrace", "gameplay burst healed: region=%u (%s) ticks %lld..%u (len=%lld)",
                   r, t->region_names[r], (long long)start, frame_no - 1u, len);
        return;
    }
    t->load_bursts_open--;
    t->transient_healed_bursts++;
    OPL_INFO_F("psxtrace", "CD-load transient absorbed: region=%u (%s) ticks %lld..%u (len=%lld, window=%u)",
               r, t->region_names[r], (long long)start, frame_no - 1u, len, t->heal_window);
}

int openpete_psxtrace_advance(openpete_psxtrace_t* t) {
    if (!t->fp) return -1;
    /* A card transfer the reference had in flight at this record's anchor
     * shows the bytes it had left at the anchor tick; it completes after
     * the compare (openpete_psx_bios_card_anchor_end). */
    openpete_psx_bios_card_anchor(t->records_consumed);
    uint32_t magic = 0, frame_no = 0, pad1 = 0, pad2 = 0, pc = 0;
    uint64_t total_oracle = 0;
    if (read_u32_le(t->fp, &magic)) {
        if (feof(t->fp)) return 0;
        return -1;
    }
    if (magic != PSXTRACE_FRMR_MAGIC) {
        OPL_ERROR_F("psxtrace",
                    "record %u: bad magic 0x%08x (expected 'FRMR')",
                    t->records_consumed, magic);
        return -1;
    }
    if (read_u32_le(t->fp, &frame_no) ||
        read_u32_le(t->fp, &pad1)     ||
        read_u32_le(t->fp, &pad2)     ||
        read_u32_le(t->fp, &pc)       ||
        read_u64_le(t->fp, &total_oracle)) {
        OPL_ERROR_F("psxtrace", "record %u: short fixed header",
                    t->records_consumed);
        return -1;
    }
    /* Read oracle's per-region hashes. */
    uint64_t oracle_per[OPENPETE_PSXTRACE_MAX_REGIONS];
    for (uint32_t r = 0; r < t->region_count; r++) {
        if (read_u64_le(t->fp, &oracle_per[r])) {
            OPL_ERROR_F("psxtrace",
                        "record %u: short hash array at r=%u",
                        t->records_consumed, r);
            return -1;
        }
    }
    for (uint32_t r = 0; r < t->region_count; r++) {
        if (t->records_consumed > 0 && oracle_per[r] != t->prev_oracle_per[r])
            t->per_region_change_count[r]++;
        t->prev_oracle_per[r] = oracle_per[r];
    }
    /* Optional RAM payload - read it before the diff so the file pointer
     * advances regardless of whether we use it. */
    if (t->flags & PSXTRACE_FLAG_HAS_RAM) {
        uint32_t n = 0;
        if (read_u32_le(t->fp, &n)) return -1;
        if (n != OPENPETE_PSX_RAM_SIZE) {
            OPL_ERROR_F("psxtrace",
                        "record %u: ram-payload-len %u != %u "
                        "(zstd unsupported)",
                        t->records_consumed, n, OPENPETE_PSX_RAM_SIZE);
            return -1;
        }
        if (fread(t->ram_buf, 1, n, t->fp) != n) {
            OPL_ERROR_F("psxtrace",
                        "record %u: short ram payload",
                        t->records_consumed);
            return -1;
        }
    }
    (void)pc;
    /* Per-record VBL stamp: compare this record's delta from the previous
     * with openpete's, so a load whose cadence differs, or a skipped state,
     * fails at its first record with both deltas named. */
    if (t->has_vbl_stamps) {
        const int32_t op_vbl = SDL_GetAtomicInt(&openpete_vbl_device);
        if (t->records_consumed > 0)
            vbl_delta_compare(t, frame_no, (int64_t)pad2 - (int64_t)t->prev_trace_vbl,
                              (int64_t)op_vbl - (int64_t)t->prev_op_vbl);
        t->prev_trace_vbl = pad2;
        t->prev_op_vbl = op_vbl;
    }
    /* Negative control (harness): OPENPETE_PSXTRACE_POKE=ADDR:BYTE:FRAME
     * writes one byte into guest RAM at the anchor of that frame, before
     * the hashes are taken. A verify run under it must report a
     * non-transient divergence at that frame in the region holding ADDR;
     * a PASS means the gate is not looking at that byte. */
    {
        static int      s_poke_parsed = 0;
        static uint32_t s_poke_addr = 0, s_poke_frame = 0;
        static uint8_t  s_poke_val = 0;
        if (!s_poke_parsed) {
            s_poke_parsed = 1;
            const char* e = op_envrow_get("OPENPETE_PSXTRACE_POKE");
            if (e && *e) {
                unsigned a = 0, v = 0, f = 0;
                if (sscanf(e, "%i:%i:%u", &a, &v, &f) == 3) {
                    s_poke_addr = a; s_poke_val = (uint8_t)v; s_poke_frame = f;
                    s_poke_parsed = 2;
                }
            }
        }
        if (s_poke_parsed == 2 && frame_no == s_poke_frame) {
            uint8_t* ram = openpete_psx_get_ram();
            uint32_t off = s_poke_addr & (OPENPETE_PSX_RAM_SIZE - 1u);
            OPL_INFO_F("psxtrace", "poke: frame=%u 0x%08X: 0x%02X -> 0x%02X",
                       frame_no, s_poke_addr, ram[off], s_poke_val);
            ram[off] = s_poke_val;
        }
    }
    {
        const char* why = NULL;
        if (openpete_sched_failed(&why) && !t->hard_failed) {
            t->hard_failed      = 1;
            t->hard_fail_frame  = frame_no;
            t->hard_fail_region = -1;
            t->hard_fail_reason = "schedule";
            OPL_ERROR_F("psxtrace", "record %u: schedule failed: %s", frame_no, why);
        }
    }
    /* Inside a load window the loader's tick count is CPU time and the two
     * sides' records do not correspond; the record is consumed and not
     * compared, and the re-alignment at the window's end skips the rest. */
    if (openpete_sched_in_load()) {
        t->records_uncompared++;
        gte_hash_on_record(t->records_consumed, 0, (uint32_t)SDL_GetAtomicInt(&openpete_vbl_device));
        gte_ratchet_check(t);
        t->prev_trace_vbl = pad2;
        t->prev_op_vbl = (uint32_t)SDL_GetAtomicInt(&openpete_vbl_device);
        t->frames_compared++;
        t->records_consumed++;
        openpete_psx_bios_card_anchor_end();
        return 1;
    }
    /* OPENPETE_PSXTRACE_RAM_DUMP=FRAME:PATH writes openpete's RAM as it is
     * hashed for that record, for a byte diff against the reference's
     * dump at the same hit. */
    {
        static int s_rd_parsed = 0; static unsigned s_rd_frame = 0; static char s_rd_path[512];
        if (!s_rd_parsed) {
            s_rd_parsed = 1;
            const char* e = op_envrow_get("OPENPETE_PSXTRACE_RAM_DUMP");
            if (e && *e && sscanf(e, "%u:%511s", &s_rd_frame, s_rd_path) == 2) s_rd_parsed = 2;
        }
        if (s_rd_parsed == 2 && frame_no == s_rd_frame) {
            FILE* fp = fopen(s_rd_path, "wb");
            if (fp) { fwrite(openpete_psx_get_ram(), 1, OPENPETE_PSX_RAM_SIZE, fp); fclose(fp); }
            OPL_INFO_F("psxtrace", "ram dump: frame=%u -> %s%s", frame_no, s_rd_path, fp ? "" : " (open failed)");
        }
    }
    psxtrace_words_row(frame_no, (uint32_t)SDL_GetAtomicInt(&openpete_vbl_device));
    /* Compute openpete's hashes for THIS frame. */
    uint64_t op_per[OPENPETE_PSXTRACE_MAX_REGIONS];
    uint64_t total_op = gameplay_hash_compute_ex(op_per);
    /* Per-region compare with CD-load-transient heal tracking. We scan
     * every region every frame (not only when the total mismatches) so a
     * transient region that re-converges is detected even on a frame whose
     * total still differs due to another region, and so a heal that drops
     * the total back to matching is still observed. */
    static int s_dump = -1;
    if (s_dump < 0) s_dump = op_envrow_get("OPENPETE_PSXTRACE_DUMP") ? 1 : 0;

    /* A burst that opens inside a load span (a CdRead the reference issued
     * at this record, or a load burst still open) is a CD-load transient;
     * one that opens outside is a gameplay burst. */
    const int in_span = openpete_ratchet_span_open(openpete_sched_read_issued_at(frame_no), t->load_bursts_open);
    int any_mism = 0;
    for (uint32_t r = 0; r < t->region_count; r++) {
        const int in_range = (r < (uint32_t)openpete_state_region_count);
        /* gameplay_neutral: render-side region audited as gameplay-neutral;
         * host_precision: the state of a host device model coarser than
         * the hardware. Both are treated as a transient with an INFINITE
         * heal window: the divergence is counted for diagnostics but never
         * trips hard_failed. Any real gameplay coupling surfaces in the
         * tracked downstream regions (psyq_rand_seed, g_Spyro, ...). */
        const int neutral   = in_range ? (openpete_state_regions[r].gameplay_neutral
                                          || openpete_state_regions[r].host_precision) : 0;
        const int transient = neutral
                            || (in_range ? openpete_state_regions[r].cd_load_transient : 0);

        if (op_per[r] != oracle_per[r]) {
            any_mism = 1;
            t->hashes_diverged++;
            t->per_region_diverge_count[r]++;
            if (s_dump) {
                OPL_INFO_F("psxtrace",
                           "frame=%u region=%u (%s) op=0x%016llx oracle=0x%016llx",
                           frame_no, r, t->region_names[r],
                           (unsigned long long)op_per[r],
                           (unsigned long long)oracle_per[r]);
            }
            if (!t->diverged) {
                t->diverged = 1;
                t->first_divergent_frame  = frame_no;
                t->first_divergent_region = (int32_t)r;
                t->first_divergent_oracle = oracle_per[r];
                t->first_divergent_op     = op_per[r];
            }
            if (!neutral && !t->strict_diverged) {
                t->strict_diverged = 1;
                t->first_strict_divergent_frame  = frame_no;
                t->first_strict_divergent_region = (int32_t)r;
            }
            if (!transient) {
                /* A non-transient region differing is a hard regression. */
                if (!t->hard_failed) {
                    t->hard_failed     = 1;
                    t->hard_fail_frame = frame_no;
                    t->hard_fail_region = (int32_t)r;
                    t->hard_fail_oracle = oracle_per[r];
                    t->hard_fail_op     = op_per[r];
                    t->hard_fail_reason = "non-transient";
                }
            } else if (t->transient_open_frame[r] < 0) {
                transient_burst_open(t, r, frame_no, neutral, in_span);
            } else if (!neutral && (int64_t)frame_no - t->transient_open_frame[r]
                       > (int64_t)t->heal_window) {
                /* Burst outlived the tolerance window: treat as a real
                 * (non-healing) divergence. */
                if (!t->hard_failed) {
                    t->hard_failed     = 1;
                    t->hard_fail_frame = frame_no;
                    t->hard_fail_region = (int32_t)r;
                    t->hard_fail_oracle = oracle_per[r];
                    t->hard_fail_op     = op_per[r];
                    t->hard_fail_reason = "unhealed";
                }
            }
        } else if (transient && t->transient_open_frame[r] >= 0) {
            transient_burst_heal(t, r, frame_no, neutral);
        }
    }
    if (total_op != total_oracle && !any_mism) {
        /* Total mismatched but no per-region did - region traversal
         * disagreement (manifest skew, NULL-ptr deref differences). Not a
         * CD-load transient; treat as a hard failure. */
        if (!t->diverged) {
            t->diverged = 1;
            t->first_divergent_frame  = frame_no;
            t->first_divergent_region = -1;
            t->first_divergent_oracle = total_oracle;
            t->first_divergent_op     = total_op;
        }
        if (!t->hard_failed) {
            t->hard_failed     = 1;
            t->hard_fail_frame = frame_no;
            t->hard_fail_region = -1;
            t->hard_fail_oracle = total_oracle;
            t->hard_fail_op     = total_op;
            t->hard_fail_reason = "total-only";
        }
    }
    gte_hash_on_record(t->records_consumed, 1, (uint32_t)SDL_GetAtomicInt(&openpete_vbl_device));
    gte_ratchet_check(t);
    t->frames_compared++;
    t->records_consumed++;
    openpete_psx_bios_card_anchor_end();
    return 1;
}


/** @brief Write the gameplay-burst count per region as ` [NAME=N ...]`, or an empty string when there is none.
 *
 * @param t The trace.
 * @param out Receives the text, truncated to cap.
 * @param cap Size of out. */
static void gameplay_burst_breakdown(const openpete_psxtrace_t* t, char* out, size_t cap) {
    size_t n = 0;
    out[0] = 0;
    for (uint32_t r = 0; r < t->region_count && n + 1 < cap; r++) {
        if (!t->per_region_gameplay_bursts[r]) continue;
        n += (size_t)snprintf(out + n, cap - n, "%s%s=%u", n ? " " : " [", t->region_names[r],
                              t->per_region_gameplay_bursts[r]);
    }
    if (n && n + 1 < cap) snprintf(out + n, cap - n, "]");
}

/** @brief Log the ratchet summary and stale entries, and fail a complete run with stale entries under OPENPETE_PSXTRACE_RATCHET_STRICT=1.
 *
 * A stale entry is a listed event the run did not produce: the row
 * improved and the list is due a tighten. It fails only in the strict mode.
 * @param t The trace.
 * @param eof_reached Nonzero when every record was consumed. */
static void ratchet_finalize(openpete_psxtrace_t* t, int eof_reached) {
    const uint32_t stale = openpete_ratchet_report(eof_reached);
    const char* e = op_envrow_get("OPENPETE_PSXTRACE_RATCHET_STRICT");
    if (stale == 0 || !(e && strcmp(e, "1") == 0)) return;
    OPL_ERROR_F("psxtrace", "ratchet: %u stale entr%s under OPENPETE_PSXTRACE_RATCHET_STRICT=1; tighten the list",
                stale, stale == 1 ? "y" : "ies");
    if (t->hard_failed) return;
    t->hard_failed      = 1;
    t->hard_fail_frame  = t->frame_count;
    t->hard_fail_region = -1;
    t->hard_fail_reason = "ratchet-stale";
}

void openpete_psxtrace_finalize(openpete_psxtrace_t* t) {
    /* A transient burst still open when the WHOLE trace was consumed never
     * re-converged -> hard fail. But if the run was cut short (frame-limit,
     * crash, fast smoke) before the trace's end, an open burst is merely
     * unverified, not a failure - only promote when we actually hit EOF. */
    int eof_reached = (t->records_consumed >= t->frame_count);
    /* Ratchet: a tolerated row's divergence count over the full run may
     * not exceed the baseline its manifest row records. */
    if (eof_reached) {
        for (uint32_t r = 0; r < t->region_count; r++) {
            if (r >= (uint32_t)openpete_state_region_count) break;
            int32_t base = openpete_state_regions[r].diverge_baseline;
            if (base < 0) continue;
            uint64_t n = t->per_region_diverge_count[r];
            if (n > (uint64_t)base) {
                OPL_ERROR_F("psxtrace",
                            "ratchet: region=%u (%s) diverged on %llu records, "
                            "baseline %d",
                            r, t->region_names[r], (unsigned long long)n, base);
                if (!t->hard_failed) {
                    t->hard_failed      = 1;
                    t->hard_fail_frame  = t->frame_count;
                    t->hard_fail_region = (int32_t)r;
                    t->hard_fail_reason = "ratchet";
                }
            }
        }
    }
    for (uint32_t r = 0; r < t->region_count; r++) {
        if (t->transient_open_frame[r] < 0) continue;
        const int neutral = (r < (uint32_t)openpete_state_region_count)
                          && (openpete_state_regions[r].gameplay_neutral
                              || openpete_state_regions[r].host_precision);
        if (neutral) {
            /* A gameplay_neutral or host_precision row has no heal window;
             * an open burst at EOF is counted, never promoted. */
            OPL_INFO_F("psxtrace",
                       "%s region=%u (%s) diverging at EOF "
                       "(burst opened tick %lld)",
                       openpete_state_regions[r].host_precision ? "host_precision" : "gameplay_neutral",
                       r, t->region_names[r],
                       (long long)t->transient_open_frame[r]);
            continue;
        }
        if (eof_reached) {
            OPL_ERROR_F("psxtrace",
                        "CD-load transient in region=%u (%s) opened at tick "
                        "%lld never re-converged before EOF",
                        r, t->region_names[r],
                        (long long)t->transient_open_frame[r]);
            if (!t->hard_failed) {
                t->hard_failed     = 1;
                t->hard_fail_frame = (uint32_t)t->transient_open_frame[r];
                t->hard_fail_region = (int32_t)r;
                t->hard_fail_reason = "unhealed-eof";
            }
        } else {
            OPL_INFO_F("psxtrace",
                       "run ended early (%u/%u records) with region=%u (%s) "
                       "mid-transient (opened tick %lld) - unverified, not a failure",
                       t->records_consumed, t->frame_count, r, t->region_names[r],
                       (long long)t->transient_open_frame[r]);
        }
    }
    openpete_sched_summary();
    openpete_cdrom_mmio_summary();
    gte_hash_summary();
    ratchet_finalize(t, eof_reached);
    {
        uint32_t held, ref_timed, steps, fallbacks;
        openpete_psx_bios_card_anchor_counts(&held, &ref_timed, &steps, &fallbacks);
        OPL_INFO_F("psxtrace", "card: transfers held for an anchor=%u timed by the reference's steps=%u steps run to an anchor tick=%u completed without their anchor=%u",
                   held, ref_timed, steps, fallbacks);
    }
    if (t->hard_failed) {
        int32_t r = t->hard_fail_region;
        OPL_INFO_F("psxtrace",
                   "  hard fail: %s at frame=%u region=%d (%s)",
                   t->hard_fail_reason ? t->hard_fail_reason : "?",
                   t->hard_fail_frame, (int)r,
                   (r >= 0 && r < (int32_t)t->region_count)
                       ? t->region_names[r] : "<total>");
    }
    char gp[512];
    gameplay_burst_breakdown(t, gp, sizeof(gp));
    OPL_INFO_F("psxtrace",
               "verdict: %s (hard_failed=%d, CD-load transients absorbed=%llu, "
               "gameplay bursts=%llu%s, heal_window=%u ticks, neutral bursts=%llu)",
               t->hard_failed ? "FAIL" : "PASS", t->hard_failed,
               (unsigned long long)t->transient_healed_bursts,
               (unsigned long long)t->gameplay_bursts, gp,
               t->heal_window,
               (unsigned long long)t->neutral_bursts);
}

void openpete_psxtrace_close(openpete_psxtrace_t* t) {
    if (t->fp) { fclose(t->fp); t->fp = NULL; }
    free(t->ram_buf);
    t->ram_buf = NULL;
    free(t->stamps);
    t->stamps = NULL;
    free(t->anchor_ticks);
    t->anchor_ticks = NULL;
}

/** @brief Log the per-region divergence frequency: how many compared records each region diverged on.
 *
 * A region that diverges on every record is a persistent state difference;
 * one that flickers is aliasing or an intermittent leak.
 * @param t The trace. */
static void report_region_divergence(const openpete_psxtrace_t* t) {
    if (t->frames_compared == 0 || t->hashes_diverged == 0) return;
    for (uint32_t r = 0; r < t->region_count; r++) {
        const uint64_t n = t->per_region_diverge_count[r];
        if (n > 0)
            OPL_INFO_F("psxtrace", "  region[%u] %s: %llu/%llu frames diverged",
                       r, t->region_names[r], (unsigned long long)n,
                       (unsigned long long)t->frames_compared);
    }
}

/** @brief Log the regions whose reference hash never changed, split by whether the manifest marks them constant_ok.
 *
 * Engagement per region: a row whose reference hash never changed across
 * the run was compared on a constant.
 * @param t The trace. */
static void report_zero_change_regions(const openpete_psxtrace_t* t) {
    if (t->frames_compared <= 1) return;
    char just[1024], unjust[1024];
    size_t nj = 0, nu = 0;
    for (uint32_t r = 0; r < t->region_count; r++) {
        if (t->per_region_change_count[r] != 0) continue;
        const int ok = (r < (uint32_t)openpete_state_region_count)
                     ? openpete_state_regions[r].constant_ok : 0;
        if (ok) nj += (size_t)snprintf(just + nj, sizeof(just) - nj, " %s", t->region_names[r]);
        else    nu += (size_t)snprintf(unjust + nu, sizeof(unjust) - nu, " %s", t->region_names[r]);
    }
    OPL_INFO_F("psxtrace", "zero-change regions justified (constant_ok):%s", nj ? just : " none");
    OPL_INFO_F("psxtrace", "zero-change regions unjustified:%s", nu ? unjust : " none");
}

/** @brief Log the VBL-delta histograms of the reference and of this run, the first mismatch, and the schedule's charges.
 *
 * Logs nothing for a trace without VBL stamps.
 * @param t The trace. */
static void report_vbl_deltas(const openpete_psxtrace_t* t) {
    if (!t->has_vbl_stamps) return;
    char ht[256], ho[256];
    size_t nt = 0, no = 0;
    ht[0] = ho[0] = 0;
    for (int b = 0; b < 17; b++) {
        if (t->vbl_hist_trace[b])
            nt += (size_t)snprintf(ht + nt, sizeof(ht) - nt, " %s%d:%llu", b == 16 ? ">=" : "", b,
                                   (unsigned long long)t->vbl_hist_trace[b]);
        if (t->vbl_hist_op[b])
            no += (size_t)snprintf(ho + no, sizeof(ho) - no, " %s%d:%llu", b == 16 ? ">=" : "", b,
                                   (unsigned long long)t->vbl_hist_op[b]);
    }
    OPL_INFO_F("psxtrace", "vbl deltas: policy=%s mismatches=%llu; reference%s; openpete%s",
               t->vbl_policy_exact ? "exact" : "log",
               (unsigned long long)t->vbl_delta_mismatches, ht, ho);
    if (t->vbl_delta_mismatches)
        OPL_INFO_F("psxtrace", "  first vbl-delta mismatch: record %u reference %d openpete %d",
                   t->first_vbl_mismatch_frame, t->first_vbl_mismatch_trace,
                   t->first_vbl_mismatch_op);
    if (openpete_sched_active())
        OPL_INFO_F("psxtrace", "  schedule: %u long frames charged at the next wait, final deficit %lld; "
                   "%u records inside load windows not compared, %u reference records skipped at window ends",
                   t->vbl_long_frames, (long long)t->vbl_deficit,
                   t->records_uncompared, t->records_skipped);
}

void openpete_psxtrace_exit_report(openpete_psxtrace_t* t) {
    OPL_INFO_F("psxtrace",
               "summary: records=%u frames_compared=%llu "
               "hash_mismatches=%llu first_div_frame=%u "
               "first_non_neutral_div=%s frame=%u",
               t->records_consumed,
               (unsigned long long)t->frames_compared,
               (unsigned long long)t->hashes_diverged,
               t->diverged ? t->first_divergent_frame : 0u,
               t->strict_diverged ? t->region_names[t->first_strict_divergent_region] : "none",
               t->strict_diverged ? t->first_strict_divergent_frame : 0u);
    report_region_divergence(t);
    report_zero_change_regions(t);
    report_vbl_deltas(t);
    openpete_psxtrace_finalize(t);
}
