// games/spyro-1/main.cpp - Spyro 1 binary entry point.
//
// Tiny wrapper: parse opts, set the display name, hand off to core's run loop.
// SDL3's SDL_main.h re-#defines main -> SDL_main and supplies the platform
// entry shim (links SDL3::SDL3main); must be included by the TU with main().

#include <SDL3/SDL_main.h>
#include "openpete.h"
#include "openpete_fatal.h"
#include "openpete_config.h"
#include "openpete_log.h"
#include "openpete_keymap.h"
#include "game_extras.h"
#include "openpete_mods.h"
#include "openpete_native_render.h"
#include "openpete_ios_touch.h"
#include "recomp_attach.h"
#include "mods/mod_wad_overlay.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && TARGET_OS_IOS
#include <dirent.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <set>
#include <ctime>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* iOS: the app's file-sharing Documents folder is where the player drops
 * their own disc image (Files app -> On My iPhone -> OpenPete). Nothing is
 * bundled in the app. This
 *  - points config/state/data at Library/Application Support,
 *  - mirrors stderr to Documents/openpete-log.txt (readable from Files),
 *  - when no disc was given, adds --disc <Documents/*.cue or *.bin>.
 * Returns the argv to use (storage lives in the statics below). */
static std::vector<std::string> s_ios_args;
static std::vector<char*> s_ios_argv;

static std::string ios_find_disc(const std::string& docs) {
    std::string cue, bin;
    if (DIR* d = opendir(docs.c_str())) {
        while (dirent* e = readdir(d)) {
            const char* n = e->d_name;
            const char* dot = strrchr(n, '.');
            if (!dot || n[0] == '.') continue;
            if (!strcasecmp(dot, ".cue") && cue.empty()) cue = docs + "/" + n;
            else if ((!strcasecmp(dot, ".bin") || !strcasecmp(dot, ".iso") ||
                      !strcasecmp(dot, ".img")) && bin.empty())
                bin = docs + "/" + n;
        }
        closedir(d);
    }
    return cue.empty() ? bin : cue;
}

static char** ios_prepare_args(int& argc, char** argv) {
    const char* home = getenv("HOME");
    if (!home) return argv;
    std::string docs = std::string(home) + "/Documents";
    std::string support = std::string(home) + "/Library/Application Support";
    mkdir(support.c_str(), 0755);
    setenv("XDG_CONFIG_HOME", support.c_str(), 0);
    setenv("XDG_STATE_HOME", support.c_str(), 0);
    setenv("XDG_DATA_HOME", support.c_str(), 0);
    /* Visible folders in the Files app: "Spyro Game" (disc images), "Saves"
     * (memory cards) and "Logs". Cards written by earlier builds in
     * Application Support are copied over once. */
    std::string games = docs + "/Spyro Game", saves = docs + "/Saves",
                logs = docs + "/Logs";
    mkdir(games.c_str(), 0755);
    mkdir(saves.c_str(), 0755);
    mkdir(logs.c_str(), 0755);
    setenv("OPENPETE_CARD_DIR", saves.c_str(), 1);
    for (const char* n : {"card1.mcr", "card2.mcr"}) {
        std::string dst = saves + "/" + n;
        std::string src = support + "/openpete/cards/" + n;
        if (access(dst.c_str(), F_OK) == 0 || access(src.c_str(), F_OK) != 0) continue;
        if (FILE* in = fopen(src.c_str(), "rb")) {
            if (FILE* out = fopen(dst.c_str(), "wb")) {
                char buf[8192]; size_t k;
                while ((k = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, k, out);
                fclose(out);
            }
            fclose(in);
        }
    }
    /* One fresh log per launch: Logs/<YYYYMMDD-HHMMSS>.log (console output)
     * and Logs/<stamp>-engine.log (the engine's own log). Only the newest 10
     * launches are kept; older ones are deleted. */
    {
        char stamp[32];
        time_t now = time(nullptr);
        struct tm lt;
        localtime_r(&now, &lt);
        strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &lt);
        std::set<std::string> stamps;   /* sorted: oldest first */
        if (DIR* d = opendir(logs.c_str())) {
            while (dirent* e = readdir(d)) {
                std::string n = e->d_name;
                if (n.size() > 15 && n[8] == '-' && n.find(".log") != std::string::npos)
                    stamps.insert(n.substr(0, 15));
            }
            closedir(d);
        }
        stamps.insert(stamp);
        while (stamps.size() > 10) {
            const std::string old = *stamps.begin();
            stamps.erase(stamps.begin());
            for (const char* suf : {".log", "-engine.log"})
                remove((logs + "/" + old + suf).c_str());
        }
        std::string console = logs + "/" + stamp + ".log";
        static std::string engine = logs + "/" + stamp + "-engine.log";
        freopen(console.c_str(), "w", stderr);
        setenv("OPENPETE_LOG_FILE", engine.c_str(), 1);
    }

    bool has_disc = false;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--disc") || !strcmp(argv[i], "--exe-path") ||
            !strcmp(argv[i], "--ingest")) has_disc = true;
    for (int i = 0; i < argc; i++) s_ios_args.push_back(argv[i]);
    if (!has_disc) {
        std::string disc = ios_find_disc(games);
        if (disc.empty()) disc = ios_find_disc(docs + "/Games");   /* older builds */
        if (disc.empty()) disc = ios_find_disc(docs);
        if (disc.empty())
            fprintf(stderr, "openpete: no disc image found in %s - copy your "
                            "Spyro .cue and .bin into its Spyro Game folder with the Files app\n",
                    docs.c_str());
        else {
            fprintf(stderr, "openpete: using disc %s\n", disc.c_str());
            s_ios_args.push_back("--disc");
            s_ios_args.push_back(disc);
        }
    }
    for (auto& a : s_ios_args) s_ios_argv.push_back(a.data());
    s_ios_argv.push_back(nullptr);
    argc = (int)s_ios_args.size();
    return s_ios_argv.data();
}
#endif

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <cstdio>
/* Distribution Windows builds link as a GUI subsystem app (-mwindows) so
 * no console window pops up when an end user double-clicks. But when the
 * exe is launched from a terminal or with redirected output - cmd.exe, a
 * `> log` redirect, or WSL2 interop (which passes inherited *pipe*
 * handles, not a console) - we still want logs to flow. So: attach to a
 * parent console if there is one, then bind the C stdio streams to
 * whatever the standard OS handles actually point at (console, pipe, or
 * file). Harmless no-op for console-subsystem (dev) builds. */
static void reconnect_std(DWORD which, FILE* stream) {
    HANDLE h = GetStdHandle(which);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    int target = _fileno(stream);

    /* Leave a stream that is ALREADY wired to this handle alone. A
     * console-subsystem build - and any build whose CRT inherited its
     * handles, which is every WSL-interop launch - arrives here with
     * working stdio, and "reconnecting" it is destructive: _open_osfhandle
     * takes a SECOND CRT reference to the same HANDLE, then _dup2 closes
     * the destination fd first, which shuts that one handle for both
     * references. The stream is left pointing at a closed handle and every
     * write is silently dropped. That is what made stdout-based output
     * (--config-report, --keys-report) vanish while stderr-based output
     * (--help, the log) kept working. */
    if (target >= 0 && (HANDLE)_get_osfhandle(target) == h) {
        setvbuf(stream, NULL, _IONBF, 0);
        return;
    }

    int fd = _open_osfhandle((intptr_t)h, _O_TEXT);
    if (fd == -1) return;
    if (fd != target) { _dup2(fd, target); _close(fd); }
    setvbuf(stream, NULL, _IONBF, 0);
}
/** @brief Attaches the process to its parent console and rebinds stdout, stderr and stdin to the OS handles.
 *
 * Windows build: AttachConsole failure (parent has no console, or stdio is a
 * pipe or file) is ignored; each stream is then wired by reconnect_std to
 * whatever its standard handle refers to. */
static void openpete_attach_parent_console(void) {
    AttachConsole(ATTACH_PARENT_PROCESS);   /* ok if it fails (pipe/file) */
    reconnect_std(STD_OUTPUT_HANDLE, stdout);
    reconnect_std(STD_ERROR_HANDLE,  stderr);
    reconnect_std(STD_INPUT_HANDLE,  stdin);
}
#else
/** @brief Does nothing on a non-Windows build, where stdio is already connected. */
static void openpete_attach_parent_console(void) {}
#endif

extern "C" int spyro1_dump_sfx_pack(const char* cue_path, const char* out_dir,
                                    const char* extra_wads);
extern "C" int spyro1_extract_recomp_inputs(const char* cue_path,
                                            const char* out_dir);
extern "C" int spyro1_config_disc_identity(const char* disc_path,
                                           char* serial, size_t serial_cap,
                                           char* sha, size_t sha_cap);
extern "C" int spyro1_library_resolve(openpete_options_t* opts,
                                      char* module_path_out,
                                      size_t module_path_cap);
extern "C" void game_state_regions_register(void);
/* Mod SDK name->vaddr table, generated from manifest/symbols.toml by
 * tools/gen_mod_sdk.py into the build dir (sdk_symbols_table.c). */
extern "C" {
extern const openpete_sdk_symbol_t openpete_sdk_symbols[];
extern const size_t                openpete_sdk_symbol_count;
/* Draw-service text rasterizer (renderer/text_moby.c - that header
 * has no C++ guards, so declare the one symbol we need directly). */
int text_moby_native_mod_emit(const char* str, float x, float y,
                              float cap_h, unsigned rgb,
                              void* out_verts, int cap);
/* Moby-type registry game ops (mods/mod_moby_ops.c). */
void spyro1_moby_ops_register(void);
/* Level-slot registry game ops (mods/mod_level_ops.c). */
void spyro1_level_ops_register(void);
}
#include "dist/splash.h"
extern "C" {
extern void (*spyro1_progress_cb)(const char* stage, int done, int total);
}
#include "renderer/interp_regions.h"
#include "renderer/reextract.h"

#include <cstdio>

/** @brief Tell the player the game cannot start, then hand back the exit code.
 *
 * @param rc The exit code main returns.
 * @param why What failed, as a sentence for the player.
 * @return rc. */
static int fatal_start(int rc, const char* why) {
    openpete_fatal_message("OpenPete could not start", why);
    return rc;
}

/** @brief Parse the command line and the config stack into opts, telling the player when the settings are rejected.
 *
 * A launch with no arguments (a double-click) can only fail on the config
 * file or the environment, so only that case shows the message box; a
 * launch with arguments came from a terminal, which shows the parser's
 * message (--help also exits through the failure code). After a
 * successful parse the box is allowed for every run that is not
 * --headless.
 * @param opts Receives the options.
 * @param argc Argument count.
 * @param argv Arguments.
 * @return OPENPETE_EXIT_OK or the parser's exit code. */
static int parse_options(openpete_options_t* opts, int argc, char** argv) {
    int rc = openpete_options_parse(opts, argc, argv);
    openpete_fatal_set_interactive(!opts->headless && argc <= 1);
    if (rc != OPENPETE_EXIT_OK)
        return fatal_start(rc, "A setting in openpete.toml (or an OPENPETE_ "
                               "environment variable) was not accepted.");
    openpete_fatal_set_interactive(!opts->headless);
    return OPENPETE_EXIT_OK;
}

/** @brief Answer a config utility mode (--config-report, --keys-report) from the resolved stack.
 *
 * Mod keys are bindings too; the keys report is the audit of what an
 * install responds to, so it registers them first.
 * @param opts The parsed options.
 * @return 1 when a report was written and main should exit, else 0. */
static int report_mode(openpete_options_t* opts) {
    if (opts->config_report) { openpete_config_report(stdout); return 1; }
    if (!opts->keys_report) return 0;
    openpete_mods_register_key_defaults(opts);
    openpete_keymap_report(stdout);
    return 1;
}

/** @brief Spyro 1 entry point: parse the options, resolve the disc and the recomp module, and run the game.
 *
 * @param argc Argument count.
 * @param argv Arguments.
 * @return The process exit code (OPENPETE_EXIT_*, or 1 on a startup failure). */
#if defined(__APPLE__) && TARGET_OS_IOS
static int spyro_main_impl(int argc, char** argv) {
    argv = ios_prepare_args(argc, argv);
#else
int main(int argc, char** argv) {
#endif
    /* Reconnect stdout/stderr to the parent terminal on a GUI-subsystem
     * (distribution) Windows build; no-op elsewhere. Before any output. */
    openpete_attach_parent_console();

    /* MinGW buffers stderr when it isn't a TTY (true for `>file 2>&1`
     * and for WSL2 interop pipes). abort() - which the PSYQ stubs use to
     * surface unimplemented-surface hits - doesn't flush, so otherwise
     * useful diagnostics get dropped right before exit. Unbuffer once at
     * startup. Linux behaviour is unchanged (line-buffered -> unbuffered
     * is fine for stderr). */
    setvbuf(stderr, NULL, _IONBF, 0);

    openpete_options_t opts;
    openpete_options_init(&opts);
    opts.display_name = game_get_display_name();

    /* openpete.toml scopes, registered before the parse: the config stack
     * is resolved inside openpete_options_parse and needs to know which
     * game it is configuring and how to identify the disc that will boot. */
    openpete_config_set_game_id(game_get_id());
    openpete_config_set_disc_identity_fn(spyro1_config_disc_identity);

    int rc = parse_options(&opts, argc, argv);
    if (rc != OPENPETE_EXIT_OK) return rc;
    if (report_mode(&opts)) return 0;

    /* Bring the logger and its file mirror up before the recomp module is
     * attached. First boot builds that module, and a build that fails is
     * exactly the report we need a file for - opening the sink inside
     * openpete_run() would be too late to record it. */
    openpete_log_init(opts.log_format, opts.log_level_spec);
    if (openpete_log_file_open(opts.log_file) == 0)
        OPL_INFO_F("log", "log file: %s (build %s %s)",
                   openpete_log_file_path(), __DATE__, __TIME__);

    /* Mod framework: hand the loader this game's symbol table so mods
     * override by name ("CameraUpdate") instead of raw vaddr. The loader
     * itself runs from openpete_run() after all setup. */
    openpete_mods_set_symbol_table(openpete_sdk_symbols,
                                   openpete_sdk_symbol_count);
    /* ...and the draw service's text rasterizer (Spyro's 3D gold
     * text-moby glyphs - the same font as the FPS overlay). */
    openpete_mods_draw_set_text_fn(text_moby_native_mod_emit);
    openpete_ios_touch_install();   /* on-screen controller + MENU button (iOS only) */
    /* ...and the content registries' game ops (moby classes, level slots). */
    spyro1_moby_ops_register();
    spyro1_level_ops_register();
    /* Level-segment asset overlay: needs the disc image to read
     * the WAD TOC (lazy - first CdRead). */
    spyro1_mod_wad_configure(opts.disc_path);

    /* Standalone extraction stage - carve PSX.EXE +
     * overlay blobs from the disc and exit (also the first stage of the
     * first-boot pipeline). Runs before module attach: extraction must
     * work when no module exists yet. */
    if (opts.extract_recomp_inputs_dir) {
        return spyro1_extract_recomp_inputs(opts.disc_path,
                                            opts.extract_recomp_inputs_dir)
                   ? 1 : 0;
    }

    /* Build-time mod compile (--compile-mods): compile every mod in the
     * resolved mods dir against <exe>/sdk and exit - the cmake
     * `spyro1_mods` step for native presets; also pre-warms a dist
     * install's compile-on-boot cache. Needs no disc/library/window. */
    if (opts.compile_mods)
        return openpete_mods_compile_all(&opts) == 0 ? 0 : 1;

    /* sfx pack census (--dump-sfx-pack): walk the disc's WAD (+ custom
     * level files) and exit. Needs a disc, which is the library's most
     * recent entry unless --disc names one: opts.disc_path is empty until
     * the library resolves it, and walking an empty path yields an empty
     * census. The splash stays off - this is a batch command and must not
     * open a window to ask which version to census. */
    if (opts.dump_sfx_pack_dir) {
        if (!opts.disc_path && !opts.exe_path) {
            spyro1_splash_set_enabled(0);
            (void)spyro1_library_resolve(&opts, nullptr, 0);
        }
        return spyro1_dump_sfx_pack(opts.disc_path, opts.dump_sfx_pack_dir,
                                    opts.dump_sfx_wads) == 0 ? 0 : 1;
    }

    /* Resolve disc + module through the
     * content-addressed library (--ingest copies an image in; no disc
     * at all boots the most recent library entry). Explicit --disc
     * bypasses the library entirely (dev/CI path). The splash renders
     * the waits (ingest copy, first-boot build), the version selector,
     * and the drag-a-disc first-run screen; it lazy-opens only when
     * one of those is actually needed. */
    spyro1_splash_set_enabled(!opts.headless);
    /* Open at the game window's size (an explicit --window carries
     * through) so the vk-mode window adoption below needs no resize. */
    spyro1_splash_set_window_size(opts.window_w, opts.window_h);
    spyro1_progress_cb = spyro1_splash_progress;

    static char library_module_path[4096];
    if (spyro1_library_resolve(&opts, library_module_path,
                               sizeof library_module_path) != 0)
        return fatal_start(1, "The game library could not be read.");

    if (!opts.disc_path && !opts.exe_path && !opts.headless) {
        /* Nothing to boot anywhere: first run. DROP mode. */
        if (spyro1_splash_open() == 0) {
            const char* dropped = spyro1_splash_wait_for_disc();
            if (!dropped) return 0;   /* user closed the window */
#if defined(__APPLE__) && TARGET_OS_IOS
            /* Run the disc in place from Documents; ingesting would copy
             * ~700 MB into the app's library for nothing. */
            opts.disc_path = dropped;
#else
            opts.ingest_path = dropped;
            if (spyro1_library_resolve(&opts, library_module_path,
                                       sizeof library_module_path) != 0)
                return fatal_start(1, "The disc image could not be added to the game library.");
#endif
        }
    }

    {
        int src_rc = openpete_options_require_exe_source(&opts);
        if (src_rc != OPENPETE_EXIT_OK)
            return fatal_start(src_rc, "No Spyro the Dragon disc image was found.");
    }

    /* The runtime reaches recompiled code only
     * through the recomp-module descriptor. Static builds register the
     * linked-in module; shared-linkage builds dlopen spyro1-recomp and
     * resolve the same descriptor. Must precede any dispatch. */
    const char* module_override = opts.recomp_module_path;
    if (!module_override && library_module_path[0])
        module_override = library_module_path;
    /* Auto-building into the module location is fine for the default
     * path and for library entries; an explicit --recomp-module points
     * at a module the user asserts exists. */
    int allow_build = (opts.recomp_module_path == NULL);
    /* Re-point the WAD overlay at the resolved disc (the library path
     * above may have filled opts.disc_path). */
    spyro1_mod_wad_configure(opts.disc_path);
    if (spyro1_recomp_attach(module_override, opts.disc_path, allow_build) != 0)
        return fatal_start(1, "The game code built from the disc could not be loaded or built.");

    /* Mod compile-on-boot: compile any
     * stale enabled source mods behind the splash while it is still
     * alive - run_task lazy-opens the window only if there is real work,
     * so a boot with nothing stale never flashes it. Loading stays in
     * openpete_run(); this pass only warms the build cache. */
    openpete_mods_prepare(&opts, spyro1_splash_progress,
                          spyro1_splash_run_task);

    /* In-process continuation: the splash's job ends where the game
     * window begins. Every windowed run ADOPTS the splash window
     * (native_render retitles + reuses it) so the window never closes and
     * reopens - both renderer modes display through the native window, so
     * both want the handover. Headless closes it. Progress is unhooked
     * either way - nothing may lazy-reopen a splash window mid-game. */
    spyro1_progress_cb = NULL;
    if (!opts.headless)
        opts.adopted_window = spyro1_splash_detach_window();
    else
        spyro1_splash_close();

    /* Register the interp ring's region table. Must
     * happen before openpete_run() so openpete_interp_init() (called
     * from inside the run loop) sees the regions. Explicit registration
     * instead of the weak-symbol pattern used by openpete_state_regions
     * - MinGW's PE/COFF linker mis-resolves weak overrides in this
     * configuration. */
    game_interp_register();
    /* Same explicit-registration rationale as game_interp_register()
     * (see comment above): the state-region table moved off the
     * weak-symbol pattern too. */
    game_state_regions_register();

    /* High-FPS spine: register the sub-tick re-feed orchestrator with the
     * native renderer so intermediate presents rebuild the scene against an
     * interpolated camera. Inert unless --renderer vk + --render-fps
     * exceeds the sim rate. */
    game_reextract_init();

    return openpete_run(&opts);
}

#if defined(__APPLE__) && TARGET_OS_IOS
/* Returning from main does not end an iOS app (UIKit's run loop keeps the
 * process alive, so a finished or failed game left a frozen app that had to be
 * force-closed). Exit explicitly. */
int main(int argc, char** argv) {
    int rc = spyro_main_impl(argc, argv);
    fflush(stderr);
    exit(rc);
}
#endif
