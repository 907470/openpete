/* tests/unit/mod_texture_test.c - mod texture registration
 * (core/mods/mod_texture.c) at its size bounds: dimensions whose 4 * w * h
 * passes 32 bits (65536 x 65536, 2^34 bytes) or exceed the 1024 side cap
 * are refused before any allocation or copy; a 1024 x 1024 image, the
 * largest accepted, registers and reads back byte for byte. The mods calls
 * the module makes are stubs. */

#include "openpete_mods.h"
#include "openpete_thread_roles.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

unsigned openpete_mods_toggle_epoch(void) { return 0u; }
int openpete_mods_is_enabled(const char* id) { (void)id; return 1; }
const char* openpete_mods_id_of(openpete_mod_t* self) { (void)self; return "texture-test"; }
/** @brief Stub: the test runs on one thread, which holds the sim role.
 * @param site The asserting site. */
void op_role__assert_sim(op_role_site_t* site) { (void)site; }

static int s_fail;

#define CHECK(cond, msg) do {                                             \
    if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); s_fail = 1; } \
} while (0)

int main(void) {
    static unsigned char one[4] = { 1, 2, 3, 4 };
    /* The pixel pointer holds 4 bytes: a refused size reads none of it. */
    CHECK(openpete_mods_texture_register(NULL, 1, one, 65536, 65536) == -1, "65536 x 65536 accepted");
    CHECK(openpete_mods_texture_register(NULL, 2, one, 1025, 1) == -1, "1025 x 1 accepted");
    CHECK(openpete_mods_texture_register(NULL, 3, one, 1, -1) == -1, "negative height accepted");
    CHECK(openpete_mods_texture_get(1, NULL, NULL) == NULL, "refused id 1 resolves");

    const size_t n = (size_t)4 * 1024 * 1024;
    unsigned char* px = (unsigned char*)malloc(n);
    CHECK(px != NULL, "allocation");
    if (px) {
        for (size_t i = 0; i < n; i++) px[i] = (unsigned char)(i * 7u);
        CHECK(openpete_mods_texture_register(NULL, 4, px, 1024, 1024) == 0, "1024 x 1024 refused");
        int w = 0, h = 0;
        const unsigned char* got = openpete_mods_texture_get(4, &w, &h);
        CHECK(got && w == 1024 && h == 1024 && !memcmp(got, px, n), "1024 x 1024 read back differs");
        free(px);
    }
    if (s_fail) return 1;
    printf("PASS mod_texture_test\n");
    return 0;
}
