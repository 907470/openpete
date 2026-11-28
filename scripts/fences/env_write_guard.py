#!/usr/bin/env python3
"""Fence: the process environment is written only by the named boot functions.

glibc's setenv of a name the environment lacks reallocates the environ array
and frees the old one, and getenv walks that array with no lock, so a write
on one thread can free the array a getenv on another thread is reading (a
renderer worker, a Vulkan driver thread, an SDL thread). The program writes
the environment only at boot, before those threads start; a variable it
edits while it runs is a slot of core/host/env_rows.c (op_envrow_set), read
through op_envrow_get.

A write is a call of setenv, unsetenv, putenv, _putenv, _putenv_s, _wputenv,
_wputenv_s, SetEnvironmentVariable[A|W], SDL_setenv_unsafe,
SDL_unsetenv_unsafe or portable_setenv. A write is
refused unless the function whose body holds it is a BOOT entry: a
(file, function) pair with the reason the function runs before any thread
that reads the environment. A BOOT entry whose function holds no write is
refused, so the list holds only live exceptions. A declaration or definition
of a listed name is not a call.

Scope: C and C++ sources under core/ and games/, generated directories and
the decomp checkouts (games/<game>/<game>/) excluded. tests/ is out of
scope: a test process sets its environment in its own main before the code
under test starts its threads, and a stress test that writes it beside
compiles brackets the write with rhi_env_write_guard. Comments and string
literals are ignored.

Run:
  python3 scripts/fences/env_write_guard.py tree [root]   every source (build target)
  python3 scripts/fences/env_write_guard.py hook          the staged sources, read from the index
Exit: 0 clean, 66 a refused write or a stale BOOT entry, 65 VACUOUS (tree
mode found no write at all).

rumble-guard: no-launch, wslenv-guard: no-launch
"""
import os
import re
import subprocess
import sys

EXTS = (".c", ".h", ".cpp", ".hpp", ".cc", ".inc")
TOPS = ("core", "games")
WRITERS = ("setenv", "unsetenv", "putenv", "_putenv", "_putenv_s", "_wputenv", "_wputenv_s",
           "SetEnvironmentVariable", "SetEnvironmentVariableA", "SetEnvironmentVariableW",
           "SDL_setenv_unsafe", "SDL_unsetenv_unsafe", "portable_setenv")
CALL = re.compile(r"(?<![\w.>])(?:std\s*::\s*)?(" + "|".join(WRITERS) + r")\s*\(")
FUNC_HEAD = re.compile(r"(?<![\w:])((?:[A-Za-z_]\w*\s*::\s*)*[A-Za-z_]\w*)\s*\(")
SCOPE_HEAD = re.compile(r"\b(?:namespace|extern|class|struct|union|enum)\b")
NOT_FUNC = {"if", "while", "for", "switch", "return", "sizeof", "defined", "alignof",
            "_Alignof", "decltype", "__attribute__", "__declspec", "static_assert", "_Static_assert"}

# (file, function) -> why the function writes the environment before any
# thread that reads it starts.
BOOT = {
    ("core/config/config.c", "portable_setenv_soft"):
        "the full config stage (openpete_config_apply) writes the [env] winners in the "
        "options parse, before openpete_run seeds the live rows and starts the sim, "
        "render and present threads",
    ("core/config/options.c", "flag_setenv"):
        "the full options parse sets the variable --freecam-path, --freecam-pose and "
        "--player-pose stand for, before openpete_run",
    ("core/config/options.c", "env_freecam_pose_check"):
        "the full options parse unsets a refused OPENPETE_FREECAM_POSE, before openpete_run",
    ("core/config/surface_dump.c", "scrub_environment"):
        "OPENPETE_SURFACE_DUMP's selfcheck, first in openpete_game_main before any config "
        "layer or thread; the process exits after it",
    ("core/launcher/launcher_return.cpp", "capture_entry"):
        "openpete_launcher_return_arm, the first call in main, before any other thread",
    ("core/record/bugreport_replay.c", "rp_setenv"):
        "openpete_bugreport_replay_prepare in main, before the game is picked and before "
        "any thread",
    ("core/rhi/rhi_vulkan.c", "rhi_loader_env_prepare"):
        "called by a program's main after its game-neutral parse, before the log file's "
        "thread and before anything loads the Vulkan loader",
    ("core/runtime/run.c", "headless_disable_session_bus_autolaunch"):
        "run_on_sim, before SDL_Init and before the sim thread starts",
    ("core/runtime/run.c", "run_on_sim"):
        "the SDL_Init dummy-driver retry of a build without PsyCross, before any window "
        "or thread of the run",
}


def strip_code(text):
    """Blank out comments, string and character literals and preprocessor lines, keeping line breaks and offsets."""
    def blank(m):
        return re.sub(r"[^\n]", " ", m.group(0))
    pat = re.compile(r"/\*.*?\*/|//[^\n]*|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'|^[ \t]*#(?:[^\n]*\\\n)*[^\n]*",
                     re.S | re.M)
    return pat.sub(blank, text)


def head_name(header):
    """The function a `{` opens when its header (the text since the last `;`, `{` or `}`) declares one, else None."""
    if SCOPE_HEAD.search(header) and "(" not in header:
        return None
    for m in FUNC_HEAD.finditer(header):
        name = m.group(1).replace(" ", "")
        if name.split("::")[-1] in NOT_FUNC:
            continue
        if "=" in header[:m.start()]:
            return None                       # an initializer, not a definition
        return name
    return None


def bodies(code):
    """(name, start, end) of each outermost function body in stripped code.

    A `{` outside every function body opens a function when its header names
    one (head_name), else a scope (extern "C", a namespace, a class, a struct,
    an initializer) whose inner functions are still found; a `{` inside a
    function body opens a block of it."""
    out, stack, last = [], [], 0
    for i, c in enumerate(code):
        if c == "{":
            if any(kind == "fn" for kind, _, _ in stack):
                stack.append(("block", None, i))
            else:
                name = head_name(code[last:i])
                stack.append(("fn", name, i) if name else ("scope", None, i))
            last = i + 1
        elif c == "}":
            if stack:
                kind, name, start = stack.pop()
                if kind == "fn":
                    out.append((name, start, i))
            last = i + 1
        elif c == ";":
            last = i + 1
    return out


def scan(rel, text):
    """(writes, [(function, line, call)]) of a source: every write inside a function body."""
    code = strip_code(text)
    found = []
    for name, start, end in bodies(code):
        for m in CALL.finditer(code, start, end):
            line = code.count("\n", 0, m.start()) + 1
            found.append((name.split("::")[-1], line, m.group(1)))
    return found


def in_scope(rel):
    """Whether a repo-relative path is a scanned source."""
    if not rel.endswith(EXTS) or not rel.startswith(tuple(t + "/" for t in TOPS)):
        return False
    parts = rel.split("/")
    if "generated" in parts:
        return False
    return not (len(parts) > 2 and parts[0] == "games" and parts[2] == parts[1])


def tree_sources(root):
    """(rel, text) of every in-scope source under root."""
    for top in TOPS:
        for d, dirs, files in os.walk(os.path.join(root, top)):
            rel_d = os.path.relpath(d, root)
            dirs[:] = sorted(x for x in dirs if in_scope(os.path.join(rel_d, x, "x.c")))
            for f in sorted(files):
                rel = os.path.join(rel_d, f)
                if in_scope(rel):
                    with open(os.path.join(root, rel), encoding="utf-8", errors="replace") as fh:
                        yield rel, fh.read()


def staged_sources(root):
    """(rel, text) of every staged in-scope source, read from the index."""
    names = subprocess.run(["git", "-C", root, "diff", "--cached", "--name-only", "--diff-filter=ACMR"],
                           capture_output=True, text=True, check=True).stdout.split()
    for rel in (n for n in names if in_scope(n)):
        p = subprocess.run(["git", "-C", root, "show", ":" + rel], capture_output=True, text=True)
        if p.returncode == 0:
            yield rel, p.stdout


def check(sources, boot=None, whole_tree=True):
    """(refusals, writes, files) over (rel, text) sources against the BOOT entries; stale entries are refused only over the whole tree."""
    boot = BOOT if boot is None else boot
    refused, used, writes, files = [], set(), 0, 0
    for rel, text in sources:
        files += 1
        for fn, line, call in scan(rel, text):
            writes += 1
            if (rel, fn) in boot:
                used.add((rel, fn))
            else:
                refused.append("%s:%d: %s() in %s, which is not a BOOT entry: a write after a thread "
                               "starts can free the environ array a getenv walks; edit a value through "
                               "op_envrow_set, or add the boot function with its reason" % (rel, line, call, fn))
    if whole_tree:
        for rel, fn in sorted(set(boot) - used):
            refused.append("%s: BOOT entry %s holds no environment write; delete the entry" % (rel, fn))
    return refused, writes, files


def main(argv):
    """Run the fence in tree or hook mode."""
    mode = argv[1] if len(argv) > 1 else "tree"
    if mode not in ("tree", "hook"):
        print(__doc__)
        return 2
    root = os.path.abspath(argv[2]) if len(argv) > 2 else \
        os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
    srcs = tree_sources(root) if mode == "tree" else staged_sources(root)
    refused, writes, files = check(srcs, whole_tree=(mode == "tree"))
    for r in refused:
        print("env-write-guard: REFUSED %s" % r)
    if mode == "tree" and writes == 0:
        print("env-write-guard: VACUOUS: zero environment writes in %d source(s) under %s" % (files, root))
        return 65
    print("env-write-guard: %s (%d write(s) in %d source(s) scanned)" % ("FAIL" if refused else "PASS", writes, files))
    return 66 if refused else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
