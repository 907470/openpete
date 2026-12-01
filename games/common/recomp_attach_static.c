// games/common/recomp_attach_static.c - static-linkage module attach.
//
// The module objects are linked into this exe (the <tag>_recomp_module
// OBJECT library), so attaching is registering the built-in descriptor. The
// shared-linkage build compiles recomp_attach_shared.c instead; both are
// selected by OPENPETE_RECOMP_LINKAGE in cmake/openpete_game.cmake.
#include "recomp_attach.h"
#include "openpete_recomp_module.h"

#include <stddef.h>

#ifdef OPENPETE_IOS_ALL_GAMES
/* One app with every game: each game's descriptor is local to its prelinked
 * object and reached through the running game's build record. */
#include "game_build.h"
#else
extern const openpete_recomp_module openpete_game_recomp_module; /* module_main.c */
#endif

/* Only a build with a first-boot pipeline loads a module from the disc
 * library; a static build carries the module in the exe. */
int openpete_game_library_module_path(const struct openpete_game_build* b, const char* entry_dir,
                                      char* out, size_t cap) {
    (void)b; (void)entry_dir; (void)out; (void)cap;
    return -1;
}

void openpete_recomp_announce_build(const char* why) { (void)why; }

int openpete_game_recomp_attach(const char* module_path_override,
                                const char* disc_path,
                                int allow_build) {
    (void)module_path_override; /* meaningful only for shared linkage */
    (void)disc_path;
    (void)allow_build;
#ifdef OPENPETE_IOS_ALL_GAMES
    const openpete_game_build_t* b = openpete_game_build();
    if (!b || !b->static_module) return -1;
    return openpete_recomp_register((const openpete_recomp_module*)b->static_module);
#else
    return openpete_recomp_register(&openpete_game_recomp_module);
#endif
}

#ifdef OPENPETE_IOS_ALL_GAMES
/* The shared code (psyq thunks, dispatch preamble, cut guard...) calls the
 * overlay entry points by name. In one app holding several games each module's
 * copy is local to its prelinked object, so these forward to the running
 * game's through its build record, as recomp_attach_shared.c does through the
 * names it resolves in a loaded module. */
#include "spyro_overlay_table.h"

static const openpete_overlay_api_t* overlay_api(void) {
    const openpete_game_build_t* b = openpete_game_build();
    return b ? (const openpete_overlay_api_t*)b->overlay_api : NULL;
}

void spyro_set_active_overlay_by_magic(uint32_t magic) {
    const openpete_overlay_api_t* a = overlay_api();
    if (a) a->set_active_by_magic(magic);
}

uint32_t spyro_get_active_overlay_magic(void) {
    const openpete_overlay_api_t* a = overlay_api();
    return a ? a->get_active_magic() : 0u;
}

const spyro_overlay_entry_t* spyro_overlay_find(uint32_t magic) {
    const openpete_overlay_api_t* a = overlay_api();
    return a ? (const spyro_overlay_entry_t*)a->find(magic) : NULL;
}

void spyro_overlay_set_resync(void (*fn)(void)) {
    const openpete_overlay_api_t* a = overlay_api();
    if (a) a->set_resync(fn);
}
#endif
