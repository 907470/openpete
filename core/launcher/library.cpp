// core/launcher/library.cpp - the content-addressed disc library shared by
// every game (layout in openpete_launcher.h).
//
// Resolution order at boot: --ingest PATH stream-hashes and copies the image
// in (dedup by content), then boots the entry; else an explicit --disc or
// exe path is the dev path and leaves the library untouched; else the
// library is scanned and the selector's pick boots: the selector shows for
// several entries, and for any number while no game is named (an executable
// linking several games, so a second game's disc can be dropped); one entry
// of a named game boots without it, and without a screen the most recently
// played boots. After ingest the player's original file is
// never needed again: engine updates rebuild a module from the library's
// own copy.
#include "launcher_internal.h"
#include "launcher_sky.h"
#include "launcher_quit.h"

#include "openpete_atomic_file.h"
#include "openpete_build_id.h"
#include "openpete_disc_build.h"
#include "openpete.h"          /* OPENPETE_EXIT_* */
#include "openpete_disc_image.h"
#include "openpete_disc_trace.h"
#include "openpete_error_ids.h"
#include "openpete_identify.h" /* openpete_game_for_serial */
#include "openpete_log.h"
#include "openpete_mods.h"   /* openpete_mods_missing_games */
#include "openpete_paths.h"    /* library root: portable vs per-user data dir */
#include "openpete_psx.h"      /* openpete_psx_read_disc_serial, openpete_psx_resolve_disc_bin */
#include "sha256.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>



namespace fs = std::filesystem;

namespace {

/** @brief Returns the disc library's root directory without creating it.
 *
 * The root is the "library" data directory openpete_paths_data_dir names,
 * or "library" beside the executable when that lookup fails. Readers
 * tolerate an absent library (nothing ingested yet), and every writer goes
 * through fs::create_directories, which makes the parents, so a query
 * (--config-report, a scope lookup) leaves no empty directory behind.
 * @return The library root path. */
fs::path library_root() {
    char dir[2048];
    if (openpete_paths_data_dir("library", dir, sizeof dir, 0) == 0) return fs::path(dir);
    char exe[2048];
    if (openpete_exe_dir(exe, sizeof exe) == 0) return fs::path(exe) / "library";
    return fs::path("library");
}

/** @brief Locates the .bin for a disc image path given on the command line, by the resolution the boot path uses.
 *
 * openpete_psx_resolve_disc_bin: a .bin, .img or .iso resolves to itself;
 * a .cue to the file its first FILE line names, else its own basename with
 * .bin, else the single .bin beside it. A cue whose tracks span several
 * FILE lines resolves to the first; the library copies that one file.
 * @param given The image path, a .bin, .img, .iso or .cue.
 * @return The .bin path, or an empty path when none is found. */
fs::path locate_bin(const fs::path& given) {
    char bin[4096];
    if (openpete_psx_resolve_disc_bin(given.string().c_str(), bin, sizeof bin, nullptr, 0) != 0)
        return {};
    return fs::path(bin);
}

/** @brief Copies a disc image while computing its SHA-256.
 *
 * Reads src through disc_image in direct mode (never the disc cache) in
 * 1 MiB chunks, writing each to dst (created or truncated) and feeding it
 * to the hash. Reports the "COPYING DISC TO YOUR LIBRARY" stage with MiB
 * counts once per 64 MiB copied (openpete_launcher_progress). A stop
 * (openpete_launcher_job_cancelled) is read before each chunk and ends the
 * copy there. The hash is finalized after a read failure or a stop too, so
 * it covers only the bytes read.
 * @param src The image to read; disc_image_open refuses one that is not
 *        a whole number of raw 2352-byte sectors.
 * @param dst The file to create or truncate.
 * @param sha_hex Receives 64 hex digits and a NUL; untouched when either file
 *        fails to open.
 * @return true when both files opened, every byte read, and dst's stream
 *         state is good after the last write, else false (a stop too). */
bool stream_hash_copy(const fs::path& src, const fs::path& dst, char sha_hex[65]) {
    disc_image_t* in = disc_image_open(src.string().c_str(), DISC_READ_DIRECT,
                                       OPENPETE_DISC_TAG_INGEST);
    if (!in) return false;
    std::unique_ptr<disc_image_t, decltype(&disc_image_close)> closer(in, &disc_image_close);
    std::ofstream out(dst, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    const uint64_t total_bytes = disc_image_size(in);
    uint64_t seen = 0;
    bool read_ok = true;
    openpete_sha256_ctx c;
    openpete_sha256_init(&c);
    std::vector<char> buf(1 << 20);
    while (seen < total_bytes) {
        if (openpete_launcher_job_cancelled()) { read_ok = false; break; }
        size_t n = total_bytes - seen < buf.size() ? (size_t)(total_bytes - seen) : buf.size();
        int r = disc_image_read_bytes(in, seen, buf.data(), n, OPENPETE_DISC_TAG_INGEST);
        openpete_disc_trace_bytes(OPENPETE_DISC_TAG_INGEST, seen, n,
                                  r < 0 ? OPENPETE_DISC_DIRECT : r);
        if (r < 0) { read_ok = false; break; }
        openpete_sha256_update(&c, buf.data(), n);
        out.write(buf.data(), (std::streamsize)n);
        seen += n;
        if (seen % (64u << 20) < (1u << 20))
            openpete_launcher_progress("COPYING DISC TO YOUR LIBRARY",
                                       (int)(seen >> 20), (int)(total_bytes >> 20));
    }
    uint8_t d[32];
    openpete_sha256_final(&c, d);
    openpete_sha256_hex(d, sha_hex);
    return read_ok && out.good();
}

struct Meta {
    fs::path dir;
    std::string label;
    std::string source;
    std::string sha;
    std::string game;   /* registered game id; "" = unidentified */
    long long last_played = 0;
    std::string build;  /* the disc's build class (openpete_disc_build_class_name); "" = not yet classified */
    bool build_warned = false;   /* the player was shown the unsupported-build warning */
    bool failed = false;   /* the entry holds a failed-build marker, of any build */
};

/** @brief Write a library entry's meta.toml from its fields, replacing the file atomically.
 *
 * Lines label, source, sha256, last_played, and game, disc_build and
 * disc_build_warned when set.
 * @param m The entry; m.dir names its directory. */
void write_meta(const Meta& m) {
    std::ostringstream f;
    f << "label = \"" << m.label << "\"\n"
      << "source = \"" << m.source << "\"\n"
      << "sha256 = \"" << m.sha << "\"\n"
      << "last_played = " << m.last_played << "\n";
    if (!m.game.empty()) f << "game = \"" << m.game << "\"\n";
    if (!m.build.empty()) f << "disc_build = \"" << m.build << "\"\n";
    if (m.build_warned) f << "disc_build_warned = 1\n";
    const std::string text = f.str();
    (void)op_atomic_write_file((m.dir / "meta.toml").string().c_str(), text.data(), text.size());
}


/** @brief Report whether an entry owns its game's box ahead of another: one that built ahead of a failed one, then the more recently played.
 *
 * @param a An entry.
 * @param b The entry it is compared with.
 * @return true when @p a ranks first. */
bool outranks(const Meta& a, const Meta& b) {
    if (a.failed != b.failed) return b.failed;
    return a.last_played > b.last_played;
}

/** @brief The registered game an image's SYSTEM.CNF serial names.
 *
 * @param image The image's cue or bin.
 * @return The game id, or "" when the image cannot be read or its serial is unregistered. */
std::string game_of_image(const fs::path& image) {
    char serial[32];
    if (openpete_psx_read_disc_serial(image.string().c_str(), serial, sizeof serial) != 0)
        return {};
    const char* g = openpete_game_for_serial(serial);
    return g ? g : "";
}

/** @brief The failed-build marker's path in an entry, beside its meta.toml.
 *
 * @param entry_dir The entry's directory.
 * @return The path. */
fs::path marker_path(const char* entry_dir) { return fs::path(entry_dir) / "build-failed.toml"; }

/** @brief Loads a library entry's meta.toml into a Meta, and whether the entry holds a failed-build marker.
 *
 * Recognizes the lines label, source, sha256, game, disc_build
 * (`key = "value"`, the value taken as the text after the opening quote
 * minus the last character), last_played (parsed with atoll) and
 * disc_build_warned (1 when set). Other lines are ignored, and a field
 * with no line keeps its default.
 * @param entry The library entry's directory.
 * @param m Receives the fields; dir is set once meta.toml has opened.
 * @return true when meta.toml opened, else false. */
bool read_meta(const fs::path& entry, Meta& m) {
    std::ifstream f(entry / "meta.toml");
    if (!f) return false;
    m.dir = entry;
    static const struct { const char* key; std::string Meta::*field; } k_str[] = {
        {"label = \"", &Meta::label}, {"source = \"", &Meta::source},
        {"sha256 = \"", &Meta::sha}, {"game = \"", &Meta::game},
        {"disc_build = \"", &Meta::build},
    };
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("last_played = ", 0) == 0) m.last_played = atoll(line.c_str() + 14);
        if (line == "disc_build_warned = 1") m.build_warned = true;
        for (const auto& k : k_str) {
            const size_t n = strlen(k.key);
            if (line.size() > n && line.rfind(k.key, 0) == 0)
                m.*k.field = line.substr(n, line.size() - n - 1);
        }
    }
    std::error_code ec;
    m.failed = fs::exists(marker_path(entry.string().c_str()), ec);
    return true;
}

/** @brief Records the game of an entry that has none, from its image's serial.
 *
 * An entry ingested before entries recorded their game is identified at its
 * first read in the library scan: the serial is read from the entry's
 * disc.cue (a SYSTEM.CNF read) and meta.toml rewritten with the game. An
 * entry whose image cannot be read, or whose serial names no registered
 * game, is left as it is and stays unidentified.
 * @param m The entry; its game is set when recorded. */
void record_game(Meta& m) {
    if (!m.game.empty()) return;
    std::string g = game_of_image(m.dir / "disc.cue");
    if (g.empty()) return;
    m.game = g;
    write_meta(m);
    OPL_INFO_F("library", "entry %s recorded as %s",
               m.dir.filename().string().c_str(), m.game.c_str());
}

/** @brief Records the build class of an entry that has none, from its image (openpete_disc_build_identify).
 *
 * An entry ingested before entries recorded their build is classified at its
 * first read in the library scan, as record_game does for the game; an image
 * that cannot be opened is left unclassified.
 * @param m The entry; its build is set when recorded. */
void record_build(Meta& m) {
    if (!m.build.empty()) return;
    openpete_disc_build_t b;
    if (openpete_disc_build_identify((m.dir / "disc.cue").string().c_str(), &b) != 0) return;
    m.build = openpete_disc_build_class_name(b.cls);
    write_meta(m);
    OPL_INFO_F("library", "entry %s: disc build %s (serial %s, exe sha256 %s)",
               m.dir.filename().string().c_str(), m.build.c_str(), b.serial, b.exe_sha256);
}

/** @brief Report whether an entry's recorded build is one OpenPete does not support.
 *
 * @param m The entry.
 * @return true for a recorded class other than supported. */
bool build_unsupported(const Meta& m) {
    return !m.build.empty() && m.build != openpete_disc_build_class_name(OPENPETE_DISC_BUILD_SUPPORTED);
}

/** @brief Tell the player an entry's disc is not a supported build, and record that they were told.
 *
 * The message (openpete_disc_build_message) goes to stderr, which a
 * command-line --ingest prints, to the log with the OP-E-DISC-BUILD
 * reference, and with screens to the game page's panel as a warning: the
 * entry stays in the library and boots. An entry with a supported or
 * unrecorded build is left alone.
 * @param m The entry; build_warned is set and meta.toml rewritten.
 * @param screens Whether screens show. */
void warn_build(Meta& m, bool screens) {
    if (!build_unsupported(m)) return;
    openpete_disc_build_t b;
    if (openpete_disc_build_identify((m.dir / "disc.cue").string().c_str(), &b) != 0) return;
    char msg[1024];
    openpete_disc_build_message(&b, 0, msg, sizeof msg);
    std::fprintf(stderr, "openpete: %s: %s %s\n", m.label.c_str(), msg, openpete_error_ref(OP_E_DISC_BUILD));
    OPL_WARN_F("library", "entry %s: %s %s", m.dir.filename().string().c_str(), msg,
               openpete_error_ref(OP_E_DISC_BUILD));
    if (screens) launcher_panel_raise(OP_E_DISC_BUILD, msg, false);
    m.build_warned = true;
    write_meta(m);
}

/** @brief Writes a library entry's disc.cue, the file the runtime boots.
 *
 * The cue declares one MODE2/2352 data track referencing the entry's copy
 * by its fixed name disc.bin, and replaces any existing cue atomically
 * (synced).
 * @param entry The library entry's directory. */
void write_cue(const fs::path& entry) {
    static const char kCue[] = "FILE \"disc.bin\" BINARY\n"
                               "  TRACK 01 MODE2/2352\n"
                               "    INDEX 01 00:00:00\n";
    (void)op_atomic_write_file((entry / "disc.cue").string().c_str(), kCue, sizeof kCue - 1);
}

/** @brief Report whether an entry is this game's: recorded for it, or unidentified.
 *
 * @param m The entry.
 * @return true when this executable may list and stamp it. */
bool entry_is_ours(const Meta& m) {
    const openpete_launcher_game* g = launcher_game();
    return m.game.empty() || !g || !g->game_id || m.game == g->game_id;
}

/* Static storage for the strings the options point into. */
char s_disc_path[4096];
/* The directory of the entry boot_entry last booted. */
char s_entry_dir[4096];
/* The game recorded on the entry boot_entry last booted; s_booted is 0 until
 * an entry boots. */
char s_selected_game[32];
int  s_booted;
/* 1 when the player picked the last selected entry on the game page; 0 for
 * a --game entry booted directly or a pick made without screens. */
bool s_page_pick;

/** @brief Write the module path the launcher's game names for a library entry.
 *
 * @param entry_dir The entry's directory.
 * @param out Receives the path, "" when the game names none (a static
 *        build, or no game installed yet); NULL for none.
 * @param cap The capacity of out. */
void entry_module_path(const char* entry_dir, char* out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    const openpete_launcher_game* g = launcher_game();
    if (g && g->module_path && g->module_path(g, entry_dir, out, cap) != 0)
        out[0] = 0;   /* static build: no module in the library */
}

/** @brief Points the options at a library entry's cue and module path and stamps the entry played.
 *
 * Copies the entry's disc.cue path and directory into static storage and
 * sets opts->disc_path to the cue, records the entry's game for
 * openpete_launcher_selected_game, and writes the module path the game's
 * module_path hook names ("" without one). The entry's last_played is
 * rewritten only for this game's entries, or for every entry while no game
 * is installed: another game's disc is refused by identification and stays
 * unplayed.
 * @param opts Receives disc_path.
 * @param m The entry to boot.
 * @param module_path_out Receives the module path, or NULL for none.
 * @param module_path_cap The capacity of module_path_out.
 * @return 0. */
int boot_entry(openpete_options_t* opts, Meta& m,
               char* module_path_out, size_t module_path_cap) {
    std::snprintf(s_disc_path, sizeof s_disc_path, "%s",
                  (m.dir / "disc.cue").string().c_str());
    std::snprintf(s_entry_dir, sizeof s_entry_dir, "%s", m.dir.string().c_str());
    opts->disc_path = s_disc_path;
    entry_module_path(s_entry_dir, module_path_out, module_path_cap);
    if (entry_is_ours(m)) {
        m.last_played = (long long)time(nullptr);
        write_meta(m);
    }
    std::snprintf(s_selected_game, sizeof s_selected_game, "%s", m.game.c_str());
    s_booted = 1;
    OPL_INFO_F("library", "booting library entry %s (%s, %s)",
               m.dir.filename().string().c_str(), m.label.c_str(),
               m.game.empty() ? "unidentified" : m.game.c_str());
    return 0;
}

/** @brief The label a new entry gets: the game's name for a known disc hash, else the image's file name.
 *
 * @param sha The disc's SHA-256 in hex.
 * @param bin The ingested image.
 * @return The label. */
std::string label_for(const char* sha, const fs::path& bin) {
    const openpete_launcher_game* g = launcher_game();
    for (int i = 0; g && i < g->known_disc_count; i++)
        if (std::strcmp(sha, g->known_discs[i].sha256) == 0) return g->known_discs[i].label;
    return bin.filename().string();
}

/** @brief Return the library entry that holds a working disc of a game: an entry with a failed-build marker holds no such disc, so it never blocks another of its game.
 *
 * @param game The game id.
 * @return The entry's directory, or an empty path when the library holds none. */
fs::path held_entry_of(const std::string& game) {
    std::error_code ec;
    for (auto& e : fs::directory_iterator(library_root(), ec)) {
        Meta m;
        if (!e.is_directory() || !read_meta(e.path(), m) || m.failed) continue;
        const std::string g = m.game.empty() ? game_of_image(m.dir / "disc.cue") : m.game;
        if (g == game) return m.dir;
    }
    return {};
}

const openpete_launcher_game* game_entry_of(const std::string& game);

/* Why the last ingest added nothing, for the game page's panel. */
struct Refusal {
    std::string text;   /* the panel's message; "" after a success */
    int err = -1;       /* its openpete_error_t */
    bool before_copy = false;   /* refused before any byte was copied */
};
Refusal s_refusal;

/** @brief Record an ingest's refusal or failure: log it and keep the panel's message.
 *
 * @param given The image path.
 * @param err The openpete_error_t the panel names.
 * @param before_copy true when nothing was copied.
 * @param why The reason for the log.
 * @param text The panel's message. */
void refuse(const char* given, int err, bool before_copy, const std::string& why, const std::string& text) {
    s_refusal = {text, err, before_copy};
    std::fprintf(stderr, "openpete: --ingest: %s; %s was not added\n", why.c_str(), given);
    OPL_ERROR_F("library", "ingest of %s refused%s: %s", given, before_copy ? " before the copy" : "", why.c_str());
}

/** @brief Identify an image before any copy: read it, its SYSTEM.CNF serial and the game the serial names, and refuse an unreadable image, a disc no game claims, a game this executable cannot run, and a game the library already holds a working disc of.
 *
 * A disc no game claims (no SYSTEM.CNF serial, or one no game registers: a
 * PAL or NTSC-J release, another program) is refused with its disc build's
 * message (openpete_disc_build_message) under OP-E-DISC-BUILD. The game must be linked and, while the launcher names no game, have a box
 * on the game page (its first-boot inputs staged); a launcher naming a game
 * takes only that game's disc. A refusal is recorded (refuse).
 * @param given The image path from --ingest or a drop, for the messages.
 * @param bin The image's .bin (locate_bin): the file the serial is read from and the copy reads.
 * @return true when the copy may start. */
bool identify(const char* given, const fs::path& bin) {
    const std::string file = fs::path(given).filename().string();
    if (disc_image_t* img = disc_image_open(bin.string().c_str(), DISC_READ_DIRECT, OPENPETE_DISC_TAG_INGEST)) {
        disc_image_close(img);
    } else {
        refuse(given, OP_E_DISC_READ, true, "the image cannot be read as a raw disc image of 2352-byte sectors",
               file + " is not a disc image OpenPete can read.\nMake a raw .bin and .cue of the disc and open the .cue.");
        return false;
    }
    char serial[32] = {};
    const bool has_serial = openpete_psx_read_disc_serial(bin.string().c_str(), serial, sizeof serial) == 0;
    const char* game = has_serial ? openpete_game_for_serial(serial) : nullptr;
    if (!game) {
        /* No game's code can run this disc: the build's own message says why
         * (a PAL or NTSC-J release, another program, no SYSTEM.CNF). */
        openpete_disc_build_t b;
        (void)openpete_disc_build_identify(bin.string().c_str(), &b);
        char msg[1024];
        openpete_disc_build_message(&b, 1, msg, sizeof msg);
        refuse(given, OP_E_DISC_BUILD, true, msg, file + ":\n" + msg);
        return false;
    }
    const openpete_launcher_game* own = launcher_game();
    const openpete_launcher_game* g = launcher_neutral() ? game_entry_of(game)
                                    : (own && own->game_id && !strcmp(own->game_id, game) ? own : nullptr);
    const std::string name = g && g->display_name ? g->display_name : game;
    if (!g || !g->on_page) {
        refuse(given, OP_E_WRONG_DISC, true,
               std::string("serial ") + serial + " is " + game +
                   (g ? ", whose first-boot inputs this package does not stage" : ", which this executable does not run"),
               file + " (serial " + serial + ") is " + name + ",\nwhich this OpenPete package does not include.");
        return false;
    }
    if (const fs::path held = held_entry_of(game); !held.empty()) {
        refuse(given, OP_E_INGEST, true,
               std::string("the library already holds a disc of ") + game + " (" + held.string() +
                   "); the library copy is unchanged",
               file + " (serial " + serial + ") was not added:\nthe library already holds a disc of " + name + " (" +
                   held.filename().string() + ").");
        return false;
    }
    OPL_INFO_F("library", "ingest of %s: serial %s, %s; identified before the copy", given, serial, game);
    return true;
}

/** @brief Copy an image into the library and return its entry directory.
 *
 * The image is identified first (identify): a refused image is not copied.
 * The copy runs on a launcher task (a window drag must not freeze it) into
 * library/ingest-tmp-<pid>/, which is renamed to
 * library/<first 16 hex digits of the SHA-256>/. An image whose content is
 * already in the library keeps its entry and the copy is removed. A new
 * entry gets disc.cue and meta.toml. Every failure is recorded for the
 * game page's panel (refuse). A quit during the copy (launcher_quit_take)
 * stops it and removes the ingest directory; no entry is installed.
 * @param given The image path from --ingest or a drop.
 * @param entry Receives the entry directory.
 * @param added Set when this ingest made the entry; false when its content was already in the library.
 * @return true on success; false after logging the failure. */
bool ingest(const char* given, fs::path& entry, bool& added) {
    added = false;
    s_refusal = {};
    fs::path bin = locate_bin(given);
    if (bin.empty()) {
        refuse(given, OP_E_DISC_READ, true, "no .bin found",
               fs::path(given).filename().string() + " names no .bin disc image.");
        return false;
    }
    if (!identify(given, bin)) return false;
    std::error_code ec;
    fs::path root = library_root();
    const long long pid = openpete_process_id();
    fs::path tmp = root / ("ingest-tmp-" + std::to_string(pid));
    fs::create_directories(tmp, ec);
    if (ec) {
        refuse(given, OP_E_LIBRARY, true, "the library folder " + root.string() + " is not writable",
               "The library folder cannot be written:\n" + root.string());
        return false;
    }
    char sha[65];
    std::fprintf(stderr, "[library] copying disc into your library...\n");
    struct CopyTask {
        const fs::path* src; fs::path dst; char* sha; bool ok;
        static int run(void* p) {
            CopyTask* t = static_cast<CopyTask*>(p);
            t->ok = stream_hash_copy(*t->src, t->dst, t->sha);
            return t->ok ? 0 : -1;
        }
    } ct{&bin, tmp / "disc.bin", sha, false};
    openpete_launcher_run_task(&CopyTask::run, &ct);
    if (!ct.ok && launcher_quit_taken()) {
        fs::remove_all(tmp, ec);
        OPL_INFO_F("library", "ingest copy of %s stopped by the quit; %s removed", given, tmp.string().c_str());
        return false;
    }
    if (!ct.ok) {
        refuse(given, OP_E_INGEST, false, "the copy failed (a read or a write)",
               fs::path(given).filename().string() + " could not be copied into the library.");
        fs::remove_all(tmp, ec);
        return false;
    }
    /* Entry dirname = first 16 hex of the sha256 (2^64 space; the full hash
     * lives in meta.toml). Keeps the deepest module-build paths inside
     * Windows' 260-char budget even under long install prefixes. */
    entry = root / std::string(sha, 16);
    if (fs::exists(entry / "disc.bin")) {
        std::fprintf(stderr, "[library] already in your library (%s)\n", sha);
        fs::remove_all(tmp, ec);
        return true;
    }
    fs::rename(tmp, entry, ec);
    if (ec) {
        refuse(given, OP_E_LIBRARY, false, "the library install failed: " + ec.message(),
               fs::path(given).filename().string() + " could not be added to the library folder.");
        fs::remove_all(tmp, ec);
        return false;
    }
    write_cue(entry);
    Meta m;
    m.dir = entry;
    m.label = label_for(sha, bin);
    m.source = bin.filename().string();
    m.sha = sha;
    m.last_played = (long long)time(nullptr);
    m.game = game_of_image(entry / "disc.cue");
    write_meta(m);
    std::fprintf(stderr, "[library] added %s (%s)\n", m.label.c_str(), sha);
    added = true;
    return true;
}

/** @brief Tell the player a disc image they added is redundant, once its game has built from the library's copy.
 *
 * The library owns the copy from then on: the module is rebuilt from it,
 * never from wherever the image came from. Said once, since the player
 * otherwise holds two copies of a ~650 MB image with nothing telling them
 * the first one is now redundant. Until the build succeeds the original is
 * the only proof the disc is theirs to retry with, so nothing is said.
 * @param m The entry the ingest added. */
void note_original_redundant(const Meta& m) {
    std::fprintf(stderr,
        "[library] your original %s is no longer needed - the copy "
        "in your library is what OpenPete uses from now on\n",
        m.source.c_str());
}

/** @brief Scan the library for this game's entries and the unidentified ones, recording each entry's game first.
 *
 * Entries recorded for another game are skipped and counted in the log.
 * Runs on the launcher's scan worker when screens show, so it reads no
 * process-wide path state: the caller resolves the root.
 * @param root The library root.
 * @return The entries. */
std::vector<Meta> scan_entries(const fs::path& root) {
    std::vector<Meta> entries;
    std::error_code ec;
    int others = 0;
    for (auto& e : fs::directory_iterator(root, ec)) {
        Meta m;
        if (!e.is_directory() || !read_meta(e.path(), m)) continue;
        record_game(m);
        record_build(m);
        if (entry_is_ours(m)) entries.push_back(m);
        else others++;
    }
    if (others > 0)
        OPL_INFO_F("library", "%d entr%s of other games not listed", others,
                   others == 1 ? "y" : "ies");
    return entries;
}

/** @brief An identified entry's label, prefixed with its game's name when the launcher names games and the label does not already start with it.
 *
 * @param m The entry.
 * @return The label. */
std::string entry_label_named(const Meta& m) {
    const openpete_launcher_game* g = launcher_game();
    const char* name = (g && g->game_name) ? g->game_name(m.game.c_str()) : nullptr;
    if (!name || !*name || m.label.rfind(name, 0) == 0) return m.label;
    return std::string(name) + " - " + m.label;
}

/** @brief The selector's label of an entry: marked when unidentified, else its named label (entry_label_named), marked when its disc is not a supported build.
 *
 * @param m The entry.
 * @return The label. */
std::string entry_label(const Meta& m) {
    if (m.game.empty()) return m.label + " (unidentified)";
    if (build_unsupported(m)) return entry_label_named(m) + " (unsupported disc)";
    return entry_label_named(m);
}

/** @brief Give each game's box its failed-build drawing exactly when the entry owning it (its first in @p order) holds a failed-build marker naming this build.
 *
 * The box also takes its unsupported-disc chip exactly when that entry's
 * recorded disc build is not supported (build_unsupported).
 * @param order The entries, most recently played first. */
void mark_failed_boxes(const std::vector<Meta*>& order) {
    std::vector<std::string> seen;
    for (const Meta* m : order) {
        if (m->game.empty() || std::find(seen.begin(), seen.end(), m->game) != seen.end()) continue;
        seen.push_back(m->game);
        launcher_page_set_failed(m->game.c_str(), library_marker_current(m->dir.string().c_str()));
        launcher_page_set_unsupported(m->game.c_str(), build_unsupported(*m));
    }
}

/** @brief Pick the entry to boot: the --game entry, else the selector, else the most recently played.
 *
 * A launch whose --game names a game (the launcher's game, or any game
 * while the launcher names none) boots that game's most recently played
 * identified entry without the selector, and with none leaves the pick
 * empty for the caller. Any other launch shows the selector, for one entry
 * too. The scripted drop (launcher_scripted_drop) is taken in every case,
 * ahead of any pick.
 * @param opts The options; game_selector is the --game value.
 * @param entries The scanned entries; not empty.
 * @param pick Receives the entry, or NULL when --game names a game with no
 *        entry.
 * @param allow_direct false to show the selector whatever --game names (the
 *        page after a --game entry could not boot).
 * @return 0, LAUNCHER_SEL_QUIT when the player quit, or
 *         LAUNCHER_SEL_DROPPED when a disc was dropped on the selector. */
int pick_entry(const openpete_options_t* opts, std::vector<Meta>& entries, Meta*& pick,
               bool allow_direct = true) {
    const bool direct = allow_direct && opts->game_selector && opts->game_selector[0];
    s_page_pick = false;
    const std::string id = !direct ? "" : launcher_neutral() ? opts->game_selector
                                                              : launcher_game()->game_id;
    pick = nullptr;
    for (auto& m : entries)
        if ((!direct || m.game == id) && (!pick || outranks(m, *pick))) pick = &m;
    if (direct) return launcher_scripted_drop() ? LAUNCHER_SEL_DROPPED : 0;
    /* The game page's entries, most recently played first: each game's box
     * goes to its first entry. */
    std::vector<Meta*> order{pick};
    for (auto& m : entries)
        if (&m != pick) order.push_back(&m);
    std::stable_sort(order.begin() + 1, order.end(), [](const Meta* a, const Meta* b) { return outranks(*a, *b); });
    std::vector<std::string> label_store;
    for (auto* m : order)
        label_store.push_back(entry_label(*m));
    std::vector<const char*> labels, games;
    for (auto& l : label_store) labels.push_back(l.c_str());
    for (auto* m : order) games.push_back(m->game.c_str());
    mark_failed_boxes(order);
    const int sel = launcher_select(labels.data(), games.data(), (int)labels.size());
    if (sel == LAUNCHER_SEL_QUIT || sel == LAUNCHER_SEL_DROPPED) return sel;
    if (sel == LAUNCHER_SEL_NOSCREEN)
        std::fprintf(stderr, "[library] %zu entr%s, no screen - booting the most recently played '%s'\n",
                     entries.size(), entries.size() == 1 ? "y" : "ies", pick->label.c_str());
    else {
        pick = order[(size_t)sel];
        s_page_pick = true;
    }
    return 0;
}

/** @brief Log each enabled mod's required game that has no disc in the library; the game page shows no mod-requirement message.
 *
 * @param opts The options naming the mods root and the enabled list. */
void note_missing_games(const openpete_options_t* opts) {
    openpete_mods_missing_games(
        opts, launcher_game() ? launcher_game()->game_id : nullptr,
        [](void* ud, const char* mod_id, const char* game) {
            (void)ud;
            OPL_WARN_F("library", "mod %s requires %s, which has no disc in the library", mod_id, game);
        },
        nullptr);
}

/** @brief Return this executable's build id: the configured version joined with the executable's size and modification time.
 *
 * A relinked executable gets a new id even when the configured version is
 * unchanged (a rebuild without a reconfigure).
 * @return The id. */
std::string build_id() {
    static std::string id;
    if (!id.empty()) return id;
    char exe_buf[4096];
    const fs::path exe = openpete_exe_path(exe_buf, sizeof exe_buf) == 0 ? fs::path(exe_buf) : fs::path();
    std::error_code ec;
    const uintmax_t size = exe.empty() ? 0 : fs::file_size(exe, ec);
    const long long mtime = exe.empty() ? 0 : (long long)fs::last_write_time(exe, ec).time_since_epoch().count();
    id = std::string(openpete_build_version()) + "-" + std::to_string(size) + "-" + std::to_string(mtime);
    return id;
}

/** @brief Return the build id a failed-build marker names.
 *
 * @param entry_dir The entry's directory.
 * @return The id, or "" when the entry holds no marker. */
std::string marker_build(const char* entry_dir) {
    std::ifstream f(marker_path(entry_dir));
    std::string line;
    while (f && std::getline(f, line))
        if (line.rfind("build = \"", 0) == 0 && line.size() > 10) return line.substr(9, line.size() - 10);
    return {};
}

/** @brief Remove every library/ingest-tmp-* directory: a copy a killed process left.
 *
 * Runs under the library lock, which every ingest holds, so no live copy
 * is among them.
 * @param root The library root. */
void sweep_ingest_dirs(const fs::path& root) {
    std::error_code ec;
    int n = 0;
    for (auto& e : fs::directory_iterator(root, ec)) {
        if (e.path().filename().string().rfind("ingest-tmp-", 0) != 0) continue;
        std::error_code rm;
        fs::remove_all(e.path(), rm);
        OPL_INFO_F("library", "stale ingest directory %s %s", e.path().string().c_str(),
                   rm ? "could not be removed" : "removed");
        n += rm ? 0 : 1;
    }
    if (n) OPL_INFO_F("library", "launch-time sweep: %d stale ingest director%s removed", n, n == 1 ? "y" : "ies");
}

intptr_t s_lock_handle = 0;
bool s_lock_held = false;
/* The launch-time jobs are queued once per process. */
bool s_jobs_queued = false;

/** @brief Return the neutral descriptor's per-game entry of a game id.
 *
 * @param game The game id.
 * @return The entry, or NULL when the launcher names a game or no linked game has the id. */
const openpete_launcher_game* game_entry_of(const std::string& game) {
    const openpete_launcher_game* n = launcher_game();
    if (!n || n->game_id || game.empty()) return nullptr;
    for (int i = 0; i < n->game_count; i++)
        if (n->games[i] && game == n->games[i]->game_id) return n->games[i];
    return nullptr;
}

/* A module build the launcher runs for the pick, on a launcher task. */
struct PickBuild {
    const openpete_launcher_game* g;
    const char* disc;
    const char* out;
    /** @brief Run the build for openpete_launcher_run_task_exclusive.
     *
     * @param p The PickBuild.
     * @return The build's status. */
    static int run(void* p) {
        PickBuild* t = static_cast<PickBuild*>(p);
        return t->g->build_module(t->g, t->disc, t->out);
    }
};

/** @brief Build an entry's module when its game's stamped path holds no file: on a launcher task with the pipeline compile paused, its progress drawn while screens show, inline without them.
 *
 * A failed build writes the entry's failed-build marker; a completed one
 * clears it; a stopped one (-2, a quit) writes none, so the next launch
 * rebuilds it in the background. The game must be installed.
 * @param g The game's per-game entry, with a build pipeline.
 * @param m The entry.
 * @return 0 when the module is there or built, -1 when the build failed or stopped. */
int build_entry_module(const openpete_launcher_game* g, const Meta& m) {
    char path[4096];
    const std::string entry = m.dir.string();
    if (g->module_path(g, entry.c_str(), path, sizeof path) != 0) return 0;
    std::error_code ec;
    if (fs::exists(path, ec)) return 0;
    const std::string disc = (m.dir / "disc.cue").string();
    OPL_INFO_F("launcher", "launcher-side module build of %s for entry %s: %s", g->game_id,
               m.dir.filename().string().c_str(), path);
    PickBuild pb{g, disc.c_str(), path};
    const int rc = openpete_launcher_run_task_exclusive(&PickBuild::run, &pb);
    if (rc == 0) {
        library_marker_clear(entry.c_str());
        return 0;
    }
    if (rc == -2) {
        OPL_INFO_F("launcher", "the module build of %s stopped; no failed-build marker written", g->game_id);
        return -1;
    }
    library_marker_write(entry.c_str(), launcher_last_stage());
    OPL_ERROR_F("launcher", "the module of %s could not be built (step: %s); see the log file",
                g->game_id, launcher_last_stage()[0] ? launcher_last_stage() : "start");
    return -1;
}

/** @brief Prepare a picked or ingested entry's game: stop other games' jobs, wait for its own, install it, then bring its asset cache up to date alongside its module build.
 *
 * The asset job (launcher_assets_start) starts first, on the ingest thread
 * while screens show (inline before the build without them), and is joined
 * after the build (build_entry_module). An entry whose failed-build marker
 * names this build is admitted by the caller.
 * @param m The entry; its game must be recorded.
 * @param context What prepares it: "ingest" or "pick".
 * @return 0 when the game can start, -1 when its module could not be built. */
int prepare_entry(const Meta& m, const char* context) {
    const openpete_launcher_game* g = game_entry_of(m.game);
    if (!g) return 0;   /* unidentified or not linked: the entry's identification refuses it */
    launcher_jobs_stop_other(g->game_id, true);
    launcher_jobs_finish_game(g->game_id);
    if (launcher_quit_taken()) return -1;
    const bool build = g->build_module && g->module_path;
    if (!build && !g->update_assets) return 0;
    g->install(g);
    launcher_jobs_token(1);
    launcher_assets_start(g, (m.dir / "disc.cue").string().c_str(), m.sha.c_str(), context);
    const int rc = build ? build_entry_module(g, m) : 0;
    launcher_assets_wait();
    launcher_jobs_token(-1);
    return rc;
}

/** @brief Offer the most recently played identified entry's game for the 3D title (launcher_title_offer).
 *
 * @param entries The scanned entries.
 * @param n The neutral descriptor listing the per-game entries. */
void offer_recent_title(const std::vector<Meta>& entries, const openpete_launcher_game* n) {
    const Meta* recent = nullptr;
    for (const auto& m : entries)
        if (!m.game.empty() && (!recent || m.last_played > recent->last_played)) recent = &m;
    for (int i = 0; recent && i < n->game_count; i++)
        if (n->games[i] && n->games[i]->game_id && recent->game == n->games[i]->game_id)
            launcher_title_offer(n->games[i], true, "the most recently played entry's game");
}

/** @brief Queue the launch-time job of every library game, once per process: the most recently played entry of each linked game with a first-boot pipeline or launcher assets, its module check skipped when its failed-build marker names this build.
 *
 * First offers the most recently played identified entry's game for the 3D
 * title (launcher_title_offer), which shows it from that game's cache.
 * @param entries The scanned entries. */
void queue_launch_jobs(const std::vector<Meta>& entries) {
    if (s_jobs_queued) return;
    s_jobs_queued = true;
    const openpete_launcher_game* n = launcher_game();
    if (!n || n->game_id) return;
    offer_recent_title(entries, n);
    for (int i = 0; i < n->game_count; i++) {
        const openpete_launcher_game* g = n->games[i];
        if (!g || (!g->build_module && !g->update_assets)) continue;
        const Meta* best = nullptr;
        for (const auto& m : entries)
            if (m.game == g->game_id && (!best || outranks(m, *best))) best = &m;
        if (!best) continue;
        const std::string dir = best->dir.string();
        bool module = g->build_module != nullptr;
        if (module && library_marker_current(dir.c_str())) {
            OPL_INFO_F("launcher", "launch-time job skipped: entry %s of %s holds a failed-build "
                       "marker of this build", best->dir.filename().string().c_str(), g->game_id);
            module = false;
        }
        if (!module && !g->update_assets) continue;
        launcher_job_add(g, dir.c_str(), (best->dir / "disc.cue").string().c_str(), best->sha.c_str(), module);
    }
}

/** @brief Raise the game page's panel for an entry whose module build failed, naming the step its failed-build marker records, and focus its game's box.
 *
 * @param m The entry.
 * @param kept true while the library keeps the entry, its box retrying it; false for an entry just removed, whose box is empty.
 * @param step The failed step's text. */
void panel_entry_failed(const Meta& m, bool kept, const std::string& step) {
    const openpete_launcher_game* g = game_entry_of(m.game);
    launcher_focus_game_set(m.game.c_str());
    launcher_panel_build_failed(m.game.c_str(), g ? g->display_name : nullptr, step.c_str(), kept);
}

/** @brief Return the step an entry's failed-build marker records.
 *
 * @param m The entry.
 * @return The step's text, "" without a marker. */
std::string marker_step(const Meta& m) {
    std::ifstream f(marker_path(m.dir.string().c_str()));
    std::string line, step;
    while (f && std::getline(f, line))
        if (line.rfind("step = \"", 0) == 0 && line.size() > 9) step = line.substr(8, line.size() - 9);
    return step;
}

/** @brief Remove a library entry, its disc copy and its modules with it, and log the outcome.
 *
 * @param dir The entry's directory.
 * @param why The reason, for the log. */
void remove_entry(const fs::path& dir, const char* why) {
    std::error_code ec;
    fs::remove_all(dir, ec);
    OPL_INFO_F("library", "entry %s %s: %s", dir.filename().string().c_str(), ec ? "could not be removed" : "removed",
               why);
}

/** @brief Remove every entry of a game holding a failed-build marker, other than one: a disc of the game has built, so a copy that did not has no further use.
 *
 * @param game The game id.
 * @param keep The entry that built. */
void remove_failed_of(const std::string& game, const fs::path& keep) {
    std::vector<fs::path> gone;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(library_root(), ec)) {
        Meta m;
        if (e.is_directory() && read_meta(e.path(), m) && m.failed && m.game == game && m.dir != keep)
            gone.push_back(m.dir);
    }
    for (const fs::path& dir : gone) remove_entry(dir, "another disc of its game has built");
}

/** @brief Conclude an ingested disc's preparation.
 *
 * A disc that built replaces any failed entry of its game, and only then is
 * the player's original called redundant. A disc this ingest added that did
 * not build is removed: the copy can only fail again, the player still holds
 * the image they just gave (nothing has called it redundant), and the empty
 * box takes another disc by click, key, pad or drop. An entry that was already
 * in the library stays, marked: it may be the only copy left, and its box
 * retries it. A build stopped by a quit writes no marker and is left for the
 * next launch.
 * @param m The entry.
 * @param added true when this ingest made the entry.
 * @param rc prepare_entry's status.
 * @return true when the game can start. */
bool conclude_ingest(const Meta& m, bool added, int rc) {
    if (rc == 0) {
        remove_failed_of(m.game, m.dir);
        if (added) note_original_redundant(m);
        return true;
    }
    if (launcher_quit_taken()) return false;
    const std::string step = marker_step(m);
    if (added) remove_entry(m.dir, "the disc added to the library did not build");
    panel_entry_failed(m, !added, step);
    return false;
}

/** @brief Raise the game page's panel for the last ingest's refusal or failure (refuse). */
void panel_refusal() {
    if (!s_refusal.text.empty()) launcher_panel_raise(s_refusal.err, s_refusal.text.c_str(), false);
}

/** @brief Ingest a disc dropped on a screen, then build its game's module, and return to the screens.
 *
 * The game page opens focused on the disc's game (launcher_focus_game_set).
 * A running job of another game is stopped at the copy's end and requeued.
 * @param path The dropped image. */
void ingest_drop(const char* path) {
    fs::path entry;
    Meta m;
    bool added = false;
    if (!ingest(path, entry, added) || !read_meta(entry, m)) {
        if (launcher_quit_taken()) return;
        OPL_ERROR_F("library", "the dropped image %s could not be added to the library", path);
        panel_refusal();
        return;
    }
    record_game(m);
    record_build(m);
    launcher_focus_game_set(m.game.c_str());
    launcher_jobs_stop_other(m.game.c_str(), true);
    if (conclude_ingest(m, added, prepare_entry(m, "ingest"))) warn_build(m, true);
}

/* pick_pass results besides 0 and the LAUNCHER_LIB_* values. */
constexpr int kPassAgain = 1;   /* show the library again */
constexpr int kPassBoot = 2;    /* boot the chosen entry */

/** @brief Admit a picked entry: refuse or retry one whose failed-build marker names this build, then prepare it (prepare_entry).
 *
 * Without screens a current marker or a failed build ends the run. With
 * screens a --game entry with a current marker shows the library, a pick
 * from the selector retries (the marker is removed), and a failed build
 * shows the library again.
 * @param m The entry.
 * @param screens Whether screens show.
 * @param direct Whether --game picked it; cleared when the library shows.
 * @return kPassBoot, kPassAgain or LAUNCHER_LIB_BUILD_FAILED. */
int admit_pick(const Meta& m, bool screens, bool& direct) {
    const std::string dir = m.dir.string();
    if (library_marker_current(dir.c_str())) {
        OPL_ERROR_F("launcher", "entry %s of %s holds a failed module build of this build (%s); "
                    "the log file names the failure", m.dir.filename().string().c_str(),
                    m.game.c_str(), marker_path(dir.c_str()).string().c_str());
        if (!screens) return LAUNCHER_LIB_BUILD_FAILED;
        if (direct) {   /* --game: the library, its box focused, with the panel */
            direct = false;
            panel_entry_failed(m, true, marker_step(m));
            return kPassAgain;
        }
        library_marker_clear(dir.c_str());   /* a pick retries */
        launcher_page_set_failed(m.game.c_str(), false);
    }
    if (prepare_entry(m, "pick") == 0) return kPassBoot;
    if (launcher_quit_taken()) return LAUNCHER_LIB_QUIT;
    if (!screens) return LAUNCHER_LIB_BUILD_FAILED;
    direct = false;
    panel_entry_failed(m, true, marker_step(m));
    return kPassAgain;
}

/** @brief One pass over the library while no game is installed: scan, queue the launch-time jobs once (running them inline without screens), pick an entry and admit it (admit_pick).
 *
 * A drop on a screen is ingested (ingest_drop) and the library shows again.
 * @param opts The options.
 * @param screens Whether screens show.
 * @param direct Whether --game picks; cleared when the library shows instead.
 * @param chosen Receives the entry to boot.
 * @return kPassBoot, kPassAgain, 0 when no entry boots, or a LAUNCHER_LIB_* value. */
int pick_pass(openpete_options_t* opts, bool screens, bool& direct, Meta& chosen) {
    struct ScanTask {
        fs::path root;
        std::vector<Meta> entries;
        /** @brief Scan the library for the launcher's game's entries, stamping the scan's start and end.
         *
         * @param p The ScanTask.
         * @return 0. */
        static int run(void* p) {
            ScanTask* t = static_cast<ScanTask*>(p);
            launcher_stamp(LAUNCHER_EV_SCAN_START);
            t->entries = scan_entries(t->root);
            launcher_stamp(LAUNCHER_EV_SCAN_END);
            return 0;
        }
    } scan{library_root(), {}};
    const int waited = launcher_await_scan(&ScanTask::run, &scan);
    for (const Meta& m : scan.entries) launcher_sky_seed(m.game.c_str());
    /* An entry classified unsupported that the player was never told about
     * (ingested before builds were classified) is warned about once. */
    for (Meta& m : scan.entries)
        if (!m.build_warned) warn_build(m, screens);
    queue_launch_jobs(scan.entries);
    if (!screens) launcher_jobs_run_inline();
    if (waited == LAUNCHER_SEL_QUIT) return LAUNCHER_LIB_QUIT;
    if (waited == LAUNCHER_SEL_DROPPED) {
        ingest_drop(launcher_dropped_path());
        return launcher_quit_taken() ? LAUNCHER_LIB_QUIT : kPassAgain;
    }
    if (scan.entries.empty()) return 0;
    note_missing_games(opts);
    Meta* pick = nullptr;
    const int rc = pick_entry(opts, scan.entries, pick, direct);
    if (rc == LAUNCHER_SEL_QUIT) return LAUNCHER_LIB_QUIT;
    if (rc == LAUNCHER_SEL_DROPPED || (!pick && screens)) {
        if (rc == LAUNCHER_SEL_DROPPED) ingest_drop(launcher_dropped_path());
        if (launcher_quit_taken()) return LAUNCHER_LIB_QUIT;
        direct = false;
        return kPassAgain;
    }
    if (!pick) return 0;   /* --game names a game with no entry: the entry's diagnostic */
    chosen = *pick;
    return admit_pick(chosen, screens, direct);
}

/** @brief Ingest the --ingest image while no game is installed and boot its entry once prepared (prepare_entry).
 *
 * With screens a refusal or a failed build clears opts->ingest_path and
 * raises the game page's panel, and the library shows. A quit during the
 * copy or the build (launcher_quit_taken) ends the pick.
 * @param opts The options; ingest_path names the image.
 * @param screens Whether screens show.
 * @param module_path_out Receives the module path, "" for none.
 * @param module_path_cap Its capacity.
 * @return 0 on a boot, kPassAgain to show the library, LAUNCHER_LIB_QUIT after a quit, or a LAUNCHER_LIB_* value without screens. */
int resolve_ingest(openpete_options_t* opts, bool screens, char* module_path_out, size_t module_path_cap) {
    fs::path entry;
    Meta m;
    bool added = false;
    if (!ingest(opts->ingest_path, entry, added) || !read_meta(entry, m)) {
        if (launcher_quit_taken()) return LAUNCHER_LIB_QUIT;
        if (!screens) return s_refusal.before_copy ? LAUNCHER_LIB_REFUSED : LAUNCHER_LIB_FAILED;
        panel_refusal();
    } else {
        record_game(m);
        record_build(m);
        if (conclude_ingest(m, added, prepare_entry(m, "ingest"))) {
            warn_build(m, screens);
            /* With screens an unsupported disc's warning shows on the game
             * page before anything boots; the player starts it from there. */
            if (!screens || !m.build_warned)
                return boot_entry(opts, m, module_path_out, module_path_cap);
        }
        if (launcher_quit_taken()) return LAUNCHER_LIB_QUIT;
        if (!screens) return LAUNCHER_LIB_BUILD_FAILED;
    }
    opts->ingest_path = nullptr;
    return kPassAgain;
}

/** @brief Resolve the pick made before any game is installed: the --ingest image, the --game entry or the selector's, each prepared (prepare_entry) before it boots.
 *
 * Without screens the launch-time jobs run inline before the pick (pick_pass).
 * @param opts The options.
 * @param module_path_out Receives the module path, "" for none.
 * @param module_path_cap Its capacity.
 * @return 0 on a boot, a bypass or no entry, else a LAUNCHER_LIB_* value. */
int resolve_pick(openpete_options_t* opts, char* module_path_out, size_t module_path_cap) {
    const bool screens = launcher_screens();
    /* A return from a game shows the game page: the inputs that boot an
     * entry without it applied to the first start. */
    if (openpete_launcher_return_count() > 0 && screens) {
        if (opts->ingest_path || (opts->game_selector && opts->game_selector[0]))
            OPL_INFO_F("library", "return: %s%s%s ignored: the game page shows", opts->ingest_path ? "--ingest" : "",
                       opts->ingest_path && opts->game_selector ? " and " : "", opts->game_selector ? "--game" : "");
        opts->ingest_path = nullptr;
        if (const char* g = openpete_launcher_return_game()) launcher_focus_game_set(g);
    }
    if (opts->ingest_path) {
        const int rc = resolve_ingest(opts, screens, module_path_out, module_path_cap);
        if (rc != kPassAgain) return rc;
    }
    if (opts->disc_path || opts->exe_path) return 0;
    bool direct = opts->game_selector && opts->game_selector[0] &&   /* --game picks until the library shows */
                  !(openpete_launcher_return_count() > 0 && screens);
    for (;;) {
        Meta chosen;
        const int rc = pick_pass(opts, screens, direct, chosen);
        if (rc == kPassAgain) continue;
        if (rc == kPassBoot) return boot_entry(opts, chosen, module_path_out, module_path_cap);
        return rc;
    }
}

}  // namespace

bool library_marker_current(const char* entry_dir) {
    return marker_build(entry_dir) == build_id();
}

void library_marker_write(const char* entry_dir, const char* step) {
    const std::string text = "build = \"" + build_id() + "\"\nstep = \"" +
                             std::string(step && *step ? step : "start") + "\"\n";
    (void)op_atomic_write_file(marker_path(entry_dir).string().c_str(), text.data(), text.size());
    OPL_INFO_F("library", "failed-build marker written: %s (build %s)",
               marker_path(entry_dir).string().c_str(), build_id().c_str());
}

void library_marker_clear(const char* entry_dir) {
    std::error_code ec;
    if (fs::remove(marker_path(entry_dir), ec))
        OPL_INFO_F("library", "failed-build marker removed: %s", marker_path(entry_dir).string().c_str());
}

void openpete_launcher_mark_build_failed(void) {
    if (!s_booted) return;
    library_marker_write(s_entry_dir, launcher_last_stage());
}

int openpete_launcher_lock(void) {
    if (s_lock_held) return 0;
    if (std::string injected; launcher_panel_inject_refusal(injected)) return -1;   /* harness: the refusal's panel */
    const fs::path root = library_root();
    std::error_code ec;
    fs::create_directories(root, ec);
    const fs::path lock = root / ".lock";
    if (const int rc = openpete_paths_lock(lock.string().c_str(), &s_lock_handle); rc != 0) return rc;
    s_lock_held = true;
    OPL_INFO_F("library", "library lock taken: %s", lock.string().c_str());
    sweep_ingest_dirs(root);
    return 0;
}

void library_lock_release(void) {
    if (!s_lock_held) return;
    openpete_paths_unlock(s_lock_handle);
    s_lock_held = false;
    OPL_INFO_F("library", "%s", "library lock released");
}

void library_ingest_drop(const char* path) { ingest_drop(path); }

int library_resolve(openpete_options_t* opts, char* module_path_out, size_t module_path_cap) {
    if (module_path_out && module_path_cap) module_path_out[0] = 0;

    /* An entry booted before the game was installed: the installed game's
     * entry boots it again, with the module path that game names for it. */
    if (s_booted && !opts->disc_path && !opts->exe_path) {
        opts->disc_path = s_disc_path;
        entry_module_path(s_entry_dir, module_path_out, module_path_cap);
        OPL_INFO_F("library", "booting the picked entry %s (%s)",
                   fs::path(s_entry_dir).filename().string().c_str(),
                   s_selected_game[0] ? s_selected_game : "unidentified");
        return 0;
    }

    /* Before any game is installed: the pick, which prepares its entry. */
    if (launcher_neutral()) return resolve_pick(opts, module_path_out, module_path_cap);

    /* --ingest PATH (or a drop): copy into the library, then boot that entry. */
    if (opts->ingest_path) {
        fs::path entry;
        Meta m;
        bool added = false;
        if (!ingest(opts->ingest_path, entry, added) || !read_meta(entry, m))
            return launcher_quit_taken() ? LAUNCHER_LIB_QUIT
                 : s_refusal.before_copy ? LAUNCHER_LIB_REFUSED : LAUNCHER_LIB_FAILED;
        record_game(m);
        return boot_entry(opts, m, module_path_out, module_path_cap);
    }

    /* Explicit --disc: dev/CI path, the library stays out of the way. */
    if (opts->disc_path || opts->exe_path) return 0;

    /* No disc given: boot from the library. An empty one falls through to
     * the caller's drop screen or its missing-disc diagnostic. */
    struct ScanTask {
        fs::path root;
        std::vector<Meta> entries;
        /** @brief Scan the library for the launcher's game's entries, stamping the scan's start and end.
         *
         * @param p The ScanTask.
         * @return 0. */
        static int run(void* p) {
            ScanTask* t = static_cast<ScanTask*>(p);
            launcher_stamp(LAUNCHER_EV_SCAN_START);
            t->entries = scan_entries(t->root);
            launcher_stamp(LAUNCHER_EV_SCAN_END);
            return 0;
        }
    } scan{library_root(), {}};
    const int waited = launcher_await_scan(&ScanTask::run, &scan);
    if (waited == LAUNCHER_SEL_QUIT) return LAUNCHER_LIB_QUIT;
    if (waited == LAUNCHER_SEL_DROPPED) {
        opts->ingest_path = launcher_dropped_path();
        return library_resolve(opts, module_path_out, module_path_cap);
    }
    std::vector<Meta>& entries = scan.entries;
    if (entries.empty()) return 0;
    note_missing_games(opts);
    Meta* pick = nullptr;
    const int rc = pick_entry(opts, entries, pick);
    if (rc == LAUNCHER_SEL_QUIT) return LAUNCHER_LIB_QUIT;
    if (rc == LAUNCHER_SEL_DROPPED) {
        opts->ingest_path = launcher_dropped_path();
        return library_resolve(opts, module_path_out, module_path_cap);
    }
    if (!pick) return 0;
    return boot_entry(opts, *pick, module_path_out, module_path_cap);
}

const char* openpete_launcher_build_id(void) {
    static const std::string id = build_id();
    return id.c_str();
}

int openpete_launcher_picked_on_page(void) { return s_booted && s_page_pick ? 1 : 0; }

const char* openpete_launcher_selected_game(void) {
    return s_booted ? s_selected_game : nullptr;
}

int openpete_library_game_disc(const char* game, char* cue, size_t cue_cap) {
    if (!game || !*game || !cue || !cue_cap) return -1;
    std::error_code ec;
    Meta best;
    for (auto& e : fs::directory_iterator(library_root(), ec)) {
        Meta m;
        if (!e.is_directory() || !read_meta(e.path(), m)) continue;
        const fs::path c = m.dir / "disc.cue";
        if (!fs::exists(c, ec)) continue;
        const std::string g = m.game.empty() ? game_of_image(c) : m.game;
        if (g == game && (best.dir.empty() || outranks(m, best))) best = m;
    }
    if (best.dir.empty()) return -1;
    std::snprintf(cue, cue_cap, "%s", (best.dir / "disc.cue").string().c_str());
    return 0;
}

int openpete_library_disc_identity(const char* disc_path, char* serial, size_t serial_cap,
                                   char* sha, size_t sha_cap) {
    if (serial && serial_cap) serial[0] = '\0';
    if (sha && sha_cap) sha[0] = '\0';

    if (!disc_path || !*disc_path) return -1;
    const fs::path image(disc_path);
    /* A library entry, an ingest source or a dev path: if the same content
     * is installed, its recorded hash names the [disc.SHA] scope. */
    std::error_code ec;
    for (auto& e : fs::directory_iterator(library_root(), ec)) {
        Meta m;
        if (!e.is_directory() || !read_meta(e.path(), m)) continue;
        if (fs::equivalent(m.dir / "disc.cue", image, ec) ||
            fs::equivalent(m.dir / "disc.bin", image, ec)) {
            if (sha && sha_cap) std::snprintf(sha, sha_cap, "%s", m.sha.c_str());
            break;
        }
    }

    if (serial && serial_cap)
        (void)openpete_psx_read_disc_serial(disc_path, serial, serial_cap);

    return (serial && serial[0]) || (sha && sha[0]) ? 0 : -1;
}
