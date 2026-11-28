/* tests/unit/mod_save_pend_test.c - the pending asynchronous-write entries a
 * savestate carries (core/mods/mod_save.c) against crafted trailers: an
 * entry whose length wraps the walk, a covered record whose index lies past
 * the descriptor's records (empty rows included), and a block whose pending
 * load candidates name a save past the card slots are refused at parse; a
 * well-formed entry still completes. The module is included whole so the
 * cases reach its pending store; the host services it calls are stubs and
 * the descriptor is an asynchronous three-record game. */

#include "../../core/mods/mod_save.c"

#include <stddef.h>

#include "guard_buf.h"

int      openpete_speculative = 0;
unsigned openpete_frame = 0u;

int op_atomic_write_file(const char* path, const void* data, size_t n) { (void)path; (void)data; (void)n; return -1; }
int openpete_memcard_file_offset(int slot, const char* name) { (void)slot; (void)name; return -1; }
int openpete_memcard_file_view(int slot, const char* name, const uint8_t** out, size_t* len) {
    (void)slot; (void)name; (void)out; (void)len;
    return -1;
}
int openpete_memcard_held_path(int slot, char* out, size_t cap) { (void)slot; (void)out; (void)cap; return 0; }
int openpete_memcard_mismatch_toast(void) { return 0; }
const char* openpete_memcard_modset_tag(int slot) { (void)slot; return ""; }
int openpete_mods_bypass_pending(uint32_t addr) { (void)addr; return 0; }
int openpete_mods_chain_has_owner(uint32_t addr, const char* owner_id) { (void)addr; (void)owner_id; return 0; }
int openpete_mods_count(void) { return 0; }

/** @brief Stub predicate: every record reads as empty. */
static int rec_empty(const uint8_t* rec) { (void)rec; return 1; }
/** @brief Stub predicate: every record passes the checksum. */
static int rec_ok(const uint8_t* rec) { (void)rec; return 1; }

static const char* const k_files[] = { "BASCUS-TESTFILE", NULL };
static const openpete_save_desc_t k_desc = {
    .file_names = k_files, .record_base = 0x80u, .record_size = 0x100u, .record_count = 3u,
    .hash_ofs = 0u, .hash_len = 16u, .is_empty = rec_empty, .checksum_ok = rec_ok, .async_write = 1,
};
static game_mod_desc_t s_game;
const game_mod_desc_t* openpete_mods_game_desc(void) { return &s_game; }
void openpete_mods_guard_enter(const char* mod_id) { (void)mod_id; }
void openpete_mods_guard_leave(void) {}
/** @brief Stub: open a dispatch site.
 * @param ctx the site's kind.
 * @return the enclosing site, always NONE here. */
openpete_mods_site_t openpete_mods_site_open(openpete_mods_ctx ctx) {
    (void)ctx;
    const openpete_mods_site_t none = {OPENPETE_MODS_CTX_NONE, 0, 0, 0};
    return none;
}
/** @brief Stub: close a dispatch site.
 * @param prev the value the open returned. */
void openpete_mods_site_close(openpete_mods_site_t prev) { (void)prev; }
const char* openpete_mods_id(int i) { (void)i; return ""; }
const char* openpete_mods_id_of(openpete_mod_t* self) { (void)self; return ""; }
int openpete_mods_is_enabled(const char* id) { (void)id; return 0; }
const char* openpete_mods_modset_tag(void) { return ""; }
void openpete_osd_notify(const char* source, const char* key, uint32_t timeout_ms, const char* fmt, ...) {
    (void)source; (void)key; (void)timeout_ms; (void)fmt;
}
void* openpete_psx_to_host_ptr(uint32_t addr) { (void)addr; return NULL; }

static int s_fail;

#define CHECK(cond, msg) do {                                             \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); s_fail = 1; } \
} while (0)

/** @brief Append a little-endian u32 to a byte buffer.
 * @param p The buffer.
 * @param n Its length so far; advanced by 4.
 * @param v The value. */
static void put32(uint8_t* p, uint32_t* n, uint32_t v) {
    memcpy(p + *n, &v, 4);
    *n += 4u;
}

/** @brief One pending entry of port @p port covering one empty record at @p index.
 * @param out Receives the entry (36 bytes).
 * @param port The card port.
 * @param index The covered record's save index.
 * @return The entry's length. */
static uint32_t empty_entry(uint8_t* out, uint32_t port, uint32_t index) {
    uint32_t n = 0;
    put32(out, &n, 36u);   /* length */
    put32(out, &n, port);
    put32(out, &n, 0u);    /* generation */
    put32(out, &n, 0x80u); /* offset */
    put32(out, &n, 0x100u);/* bytes */
    put32(out, &n, 0u);    /* enabled mods */
    put32(out, &n, 1u);    /* covered records */
    put32(out, &n, index);
    put32(out, &n, 1u);    /* empty */
    return n;
}

/** @brief A game-extra section: 16 payload bytes, a block with no rows and its trailer, then @p pend as the pending trailer.
 * @param out Receives the section.
 * @param blk The block header.
 * @param pend The pending entries.
 * @param pend_len Their length.
 * @return The section length. */
static uint32_t section(uint8_t* out, const ms_block_t* blk, const uint8_t* pend, uint32_t pend_len) {
    uint32_t n = 16u;
    memset(out, 0xA5, 16);
    memcpy(out + n, blk, sizeof *blk);
    n += (uint32_t)sizeof *blk;
    put32(out, &n, (uint32_t)sizeof *blk);
    put32(out, &n, MS_BLOCK_MAGIC);
    if (pend_len) memcpy(out + n, pend, pend_len);
    n += pend_len;
    put32(out, &n, pend_len);
    put32(out, &n, MS_PEND_MAGIC);
    return n;
}

/** @brief A well-formed block with the key unknown and no pending load. */
static ms_block_t plain_block(void) {
    ms_block_t b;
    memset(&b, 0, sizeof b);
    b.version = MS_BLOCK_VER;
    b.gen = 3;
    return b;
}

/** @brief Place crafted pending bytes in the store directly, as a load that skipped every check would. */
static void pend_set(const uint8_t* p, uint32_t n) {
    s_pend_len = 0;
    pend_append(&(ms_buf_t){ (uint8_t*)p, n, n, 0 });
}

/** @brief 1 when every member of a sidecar table holds its zero-initialised value.
 *
 * Compared member by member: the struct's padding (after ms_list_t.n) is not
 * part of its value.
 * @param t Table to test.
 * @return 1 when untouched, 0 otherwise. */
static int table_zero(const ms_table_t* t) {
    static const ms_table_t z;
    if (t->state || t->warned || memcmp(t->path, z.path, sizeof z.path) || memcmp(t->put, z.put, sizeof z.put)
        || memcmp(t->n_put, z.n_put, sizeof z.n_put) || memcmp(t->cleared, z.cleared, sizeof z.cleared))
        return 0;
    for (uint32_t i = 0; i < MS_MAX_IDX; i++) {
        if (t->idx[i].n) return 0;
        for (uint32_t j = 0; j < MS_CAP; j++)
            if (t->idx[i].s[j]) return 0;
    }
    return 1;
}

/** @brief 1 when no sidecar table of either slot was touched. */
static int tables_untouched(void) {
    return table_zero(&s_sc[0]) && table_zero(&s_sc[1]);
}

static uint8_t pend[256], sec[16 + sizeof(ms_block_t) + 8 + 256 + 8];

/** @brief A well-formed entry covering empty record 1 completes and drops that index. */
static int case_valid(void) {
    const uint32_t n = empty_entry(pend, 0u, 1u);
    const ms_block_t b = plain_block();
    const uint32_t sn = section(sec, &b, pend, n);
    CHECK(openpete_modsave_block_load(sec, sn) == 16u, "valid entry: payload length");
    CHECK(s_pend_len == n, "valid entry: pending entry not restored");
    openpete_modsave_bu_write_done(0, k_files[0], 1);
    CHECK(s_pend_len == 0u, "valid entry: completion left the entry pending");
    CHECK(s_sc[0].cleared[1] == 1u, "valid entry: index 1 not dropped");
    return s_fail;
}

/** @brief An empty covered record at an index past the records, in the store: the completion would drop a sidecar list far outside the table. */
static int case_index_store(void) {
    pend_set(pend, empty_entry(pend, 0u, 0x01000000u));
    openpete_modsave_bu_write_done(0, k_files[0], 1);
    CHECK(s_pend_len == 0u, "index past records (store): entry kept");
    CHECK(tables_untouched(), "index past records (store): a sidecar table was written");
    return s_fail;
}

/** @brief The same entry carried by a savestate section: refused at the load. */
static int case_index_section(void) {
    const uint32_t n = empty_entry(pend, 0u, 0x01000000u);
    const ms_block_t b = plain_block();
    const uint32_t sn = section(sec, &b, pend, n);
    (void)openpete_modsave_block_load(sec, sn);
    CHECK(s_pend_len == 0u, "index past records (section): malformed entry restored");
    openpete_modsave_bu_write_done(0, k_files[0], 1);
    CHECK(tables_untouched(), "index past records (section): a sidecar table was written");
    return s_fail;
}

/** @brief Index equal to the record count, the first out-of-range value. */
static int case_index_count(void) {
    pend_set(pend, empty_entry(pend, 0u, 3u));
    openpete_modsave_bu_write_done(0, k_files[0], 1);
    CHECK(tables_untouched(), "index == record_count: a sidecar table was written");
    return s_fail;
}

/** @brief Pending bytes {len 8, port 1} {len 0xFFFFFFF8, port 0}: the walk's o + len wraps to 0. */
static uint32_t wrapped(void) {
    uint32_t n = 0;
    put32(pend, &n, 8u);
    put32(pend, &n, 1u);
    put32(pend, &n, 0xFFFFFFF8u);
    put32(pend, &n, 0u);
    return n;
}

/** @brief The wrapped entry in the store: completion and issue find no entry of port 0. */
static int case_wrap_store(void) {
    const uint32_t n = wrapped();
    pend_set(pend, n);
    openpete_modsave_bu_write_done(0, k_files[0], 1);
    CHECK(s_pend_len == n, "wrapped length (done): store changed");
    static uint8_t src[0x100];
    openpete_modsave_bu_write_issue(0, k_files[0], src, 0x80, 0x100);
    CHECK(tables_untouched(), "wrapped length (issue): a sidecar table was written");
    return s_fail;
}

/** @brief The wrapped entry carried by a savestate section: refused at the load. */
static int case_wrap_section(void) {
    const uint32_t n = wrapped();
    const ms_block_t b = plain_block();
    const uint32_t sn = section(sec, &b, pend, n);
    (void)openpete_modsave_block_load(sec, sn);
    CHECK(s_pend_len == 0u, "wrapped length (section): malformed entries restored");
    return s_fail;
}

/** @brief Pending load candidates past slot * record_count: a resolve would set the key's card slot past the slots. */
static int case_cands(void) {
    ms_block_t b = plain_block();
    b.pload = 1;
    b.pload_cands = 1u << 31;
    const uint32_t sn = section(sec, &b, pend, 0u);
    (void)openpete_modsave_block_load(sec, sn);
    on_delivery(NULL);
    CHECK(s_blk.key != KEY_SET || s_blk.key_slot < MS_SLOTS, "candidate past slots: key slot out of range");
    return s_fail;
}

/** @brief The pre-commit check a savestate load runs: the malformed sections fail it, a valid one passes, and it changes no module state. */
static int case_check(void) {
    const ms_block_t b = plain_block();
    s_blk = b;
    s_blk.gen = 11;
    const ms_block_t before = s_blk;
    uint32_t sn = section(sec, &b, pend, empty_entry(pend, 0u, 2u));
    CHECK(openpete_modsave_block_check(sec, sn) == 0, "check: valid entry refused");
    sn = section(sec, &b, pend, empty_entry(pend, 0u, 0x01000000u));
    CHECK(openpete_modsave_block_check(sec, sn) == -1, "check: index past records passed");
    sn = section(sec, &b, pend, empty_entry(pend, 2u, 0u));
    CHECK(openpete_modsave_block_check(sec, sn) == -1, "check: port past the slots passed");
    sn = section(sec, &b, pend, wrapped());
    CHECK(openpete_modsave_block_check(sec, sn) == -1, "check: wrapped length passed");
    sn = section(sec, &b, pend, empty_entry(pend, 0u, 1u) - 4u);
    CHECK(openpete_modsave_block_check(sec, sn) == -1, "check: entry cut short passed");
    CHECK(s_pend_len == 0u && !memcmp(&s_blk, &before, sizeof before) && tables_untouched(),
          "check: module state changed");
    return s_fail;
}

int main(void) {
    s_game.save_desc = &k_desc;
    openpete_modsave_armed = 1;
    int fail = 0;
    fail |= guard_run("valid entry", case_valid);
    fail |= guard_run("index past records (store)", case_index_store);
    fail |= guard_run("index past records (section)", case_index_section);
    fail |= guard_run("index == record_count", case_index_count);
    fail |= guard_run("wrapped length (store)", case_wrap_store);
    fail |= guard_run("wrapped length (section)", case_wrap_section);
    fail |= guard_run("candidate past slots", case_cands);
    fail |= guard_run("pre-commit check", case_check);
    if (fail) return 1;
    printf("PASS mod_save_pend_test\n");
    return 0;
}
