/* tests/unit/mod_spv_reflect_test.c - the SPIR-V layout queries
 * (core/mods/mod_spv_reflect.c) against crafted modules, each placed so its
 * last word abuts an inaccessible page: a type or pointer instruction too
 * short for the operands a query reads, an array or member whose size
 * overflows 32 bits, a vector that names itself as its component, and a
 * member index that wraps. Each is refused (-1); a well-formed struct
 * still reports its offsets and size. One child process per case. */

#include "mod_spv_reflect.h"

#include <stdio.h>
#include <string.h>

#include "guard_buf.h"

#define OPW(wc, op) (((uint32_t)(wc) << 16) | (uint32_t)(op))
#define HDR 0x07230203u, 0x00010000u, 0u, 100u, 0u
#define NAME_S OPW(3, 5), 10u, 0x53u /* OpName %10 "S" */

/** @brief Run a struct-layout query on a guarded copy of a module.
 * @param w The words.
 * @param n Their count.
 * @param size Receives the struct size.
 * @return The query's result. */
static int layout(const uint32_t* w, size_t n, uint32_t* size) {
    const uint32_t* g = (const uint32_t*)guard_buf(w, n * 4u);
    uint32_t offs[4];
    return g ? openpete_mod_spv_struct_layout(g, n, "S", offs, 4, size) : -2;
}

/** @brief A struct of one vec4 member at offset 16 reports one member and size 32. */
static int case_valid(void) {
    static const uint32_t w[] = { HDR, NAME_S, OPW(5, 72), 10u, 0u, 35u, 16u,
                                  OPW(3, 22), 2u, 32u, OPW(4, 23), 1u, 2u, 4u, OPW(3, 30), 10u, 1u };
    uint32_t size = 0;
    const int r = layout(w, sizeof w / 4, &size);
    if (r != 1 || size != 32u) { fprintf(stderr, "valid: members %d size %u\n", r, size); return 1; }
    return 0;
}

/** @brief A member whose OpTypeVector has no component or count word, at the module's end. */
static int case_short_vector(void) {
    static const uint32_t w[] = { HDR, NAME_S, OPW(5, 72), 10u, 0u, 35u, 0u, OPW(3, 30), 10u, 1u,
                                  OPW(2, 23), 1u };
    uint32_t size = 0;
    return layout(w, sizeof w / 4, &size) != -1;
}

/** @brief A member whose OpTypeFloat has no width word, at the module's end. */
static int case_short_float(void) {
    static const uint32_t w[] = { HDR, NAME_S, OPW(5, 72), 10u, 0u, 35u, 0u, OPW(3, 30), 10u, 1u,
                                  OPW(2, 22), 1u };
    uint32_t size = 0;
    return layout(w, sizeof w / 4, &size) != -1;
}

/** @brief An array of stride 16 and length 0x10000000: the size is 2^32, which reads as 0 in 32 bits. */
static int case_array_wrap(void) {
    static const uint32_t w[] = { HDR, NAME_S, OPW(5, 72), 10u, 0u, 35u, 0u, OPW(4, 71), 2u, 6u, 16u,
                                  OPW(4, 21), 3u, 32u, 0u, OPW(4, 43), 3u, 4u, 0x10000000u,
                                  OPW(4, 28), 2u, 3u, 4u, OPW(3, 30), 10u, 2u };
    uint32_t size = 0;
    const int r = layout(w, sizeof w / 4, &size);
    if (r != -1) { fprintf(stderr, "array wrap: members %d size %u\n", r, size); return 1; }
    return 0;
}

/** @brief A float member at offset 0xFFFFFFFE: offset plus size wraps to 2. */
static int case_offset_wrap(void) {
    static const uint32_t w[] = { HDR, NAME_S, OPW(5, 72), 10u, 0u, 35u, 0xFFFFFFFEu,
                                  OPW(3, 22), 1u, 32u, OPW(3, 30), 10u, 1u };
    uint32_t size = 0;
    const int r = layout(w, sizeof w / 4, &size);
    if (r != -1) { fprintf(stderr, "offset wrap: members %d size %u\n", r, size); return 1; }
    return 0;
}

/** @brief An OpTypeVector whose component type is the vector itself. */
static int case_vector_self(void) {
    static const uint32_t w[] = { HDR, NAME_S, OPW(5, 72), 10u, 0u, 35u, 0u, OPW(3, 30), 10u, 1u,
                                  OPW(4, 23), 1u, 1u, 4u };
    uint32_t size = 0;
    return layout(w, sizeof w / 4, &size) != -1;
}

/** @brief The block at set 3 binding 1 whose OpTypePointer has no pointee word, at the module's end. */
static int case_short_pointer(void) {
    static const uint32_t w[] = { HDR, OPW(4, 71), 20u, 34u, 3u, OPW(4, 71), 20u, 33u, 1u,
                                  OPW(4, 59), 21u, 20u, 2u, OPW(2, 32), 21u };
    const uint32_t* g = (const uint32_t*)guard_buf(w, sizeof w);
    uint32_t offs[4], size = 0;
    return !g || openpete_mod_spv_block_layout(g, sizeof w / 4, 3, 1, offs, 4, &size) != -1;
}

/** @brief A member index of 0xFFFFFFFE: member + 2 wraps to 0 and passes the bound. */
static int case_member_wrap(void) {
    static const uint32_t w[] = { HDR, NAME_S, OPW(3, 30), 10u, 1u };
    const uint32_t* g = (const uint32_t*)guard_buf(w, sizeof w);
    uint32_t at = 0, stride = 0;
    return !g || openpete_mod_spv_member_array(g, sizeof w / 4, "S", 0xFFFFFFFEu, &at, &stride) != -1;
}

int main(void) {
    int fail = 0;
    fail |= guard_run("valid struct", case_valid);
    fail |= guard_run("short OpTypeVector", case_short_vector);
    fail |= guard_run("short OpTypeFloat", case_short_float);
    fail |= guard_run("array size wraps", case_array_wrap);
    fail |= guard_run("offset + size wraps", case_offset_wrap);
    fail |= guard_run("vector of itself", case_vector_self);
    fail |= guard_run("short OpTypePointer", case_short_pointer);
    fail |= guard_run("member index wraps", case_member_wrap);
    if (fail) return 1;
    printf("PASS mod_spv_reflect_test\n");
    return 0;
}
