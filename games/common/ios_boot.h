// games/common/ios_boot.h - iOS launch setup shared by every game binary:
// Documents/{Spyro Game,Saves,Logs}, per-launch logs, disc discovery.
#pragma once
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
#include "ios_launcher.h"

/* iOS: the app's file-sharing Documents folder is where the player drops
 * their own disc image (Files app -> On My iPhone -> OpenPete). Nothing is
 * bundled in the app. This
 *  - points config/state/data at Library/Application Support,
 *  - mirrors stderr to Documents/openpete-log.txt (readable from Files),
 *  - when no disc was given, shows the start screen (ios_launcher.mm) and
 *    adds --disc with the image picked there.
 * Returns the argv to use (storage lives in the statics below). */
static std::vector<std::string> s_ios_args;
static std::vector<char*> s_ios_argv;

static inline std::string ios_find_disc(const std::string& docs) {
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

static inline char** ios_prepare_args(int& argc, char** argv) {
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
    /* Settings in Files: Documents/openpete.toml is the config file (OPENPETE_CONFIG), so it can be
     * read and edited there, and the in-game settings menu saves to it. A file an earlier build
     * kept in Application Support is copied over once; otherwise a commented one is started. */
    {
        std::string cfg = docs + "/openpete.toml";
        if (access(cfg.c_str(), F_OK) != 0) {
            std::string old_cfg = support + "/openpete/openpete.toml";
            FILE* out = fopen(cfg.c_str(), "wb");
            if (out) {
                if (FILE* in = fopen(old_cfg.c_str(), "rb")) {
                    char buf[8192]; size_t k;
                    while ((k = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, k, out);
                    fclose(in);
                } else {
                    fputs("# OpenPete settings. Edit here or in the in-game settings menu (both change this file).\n"
                          "# One `name = value` per line; remove a line to go back to its default.\n"
                          "# Quit the app fully before editing it from Files.\n", out);
                }
                fclose(out);
            }
        }
        if (access(cfg.c_str(), F_OK) == 0) setenv("OPENPETE_CONFIG", cfg.c_str(), 1);
    }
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
        /* Older builds kept discs in Documents/Games or Documents itself:
         * move them into Spyro Game, where the start screen lists them. */
        for (const std::string& from : {docs + "/Games", docs}) {
            if (DIR* d = opendir(from.c_str())) {
                while (dirent* e = readdir(d)) {
                    const char* dot = strrchr(e->d_name, '.');
                    if (!dot || e->d_name[0] == '.') continue;
                    if (strcasecmp(dot, ".cue") && strcasecmp(dot, ".bin") &&
                        strcasecmp(dot, ".iso") && strcasecmp(dot, ".img")) continue;
                    rename((from + "/" + e->d_name).c_str(), (games + "/" + e->d_name).c_str());
                }
                closedir(d);
            }
        }
        /* The start screen (ios_launcher.mm): pick or add a disc, saves, logs, Play. */
        std::string disc = openpete_ios_launcher_run(games, saves, logs);
        fprintf(stderr, "openpete: using disc %s\n", disc.c_str());
        s_ios_args.push_back("--disc");
        s_ios_args.push_back(disc);
        const std::string res = openpete_ios_launcher_resolution();
        if (!res.empty()) {
            s_ios_args.push_back("--resolution");
            s_ios_args.push_back(res);
        }
    }
    for (auto& a : s_ios_args) s_ios_argv.push_back(a.data());
    s_ios_argv.push_back(nullptr);
    argc = (int)s_ios_args.size();
    return s_ios_argv.data();
}
#endif
