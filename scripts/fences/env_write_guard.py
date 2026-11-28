#!/usr/bin/env python3
"""Fence: the process environment is written only before the first thread starts, and an OPENPETE_* variable is read only through the variable store.

glibc's setenv of a name the environment lacks reallocates the environ array
and frees the old one, and getenv walks that array with no lock, so a write
on one thread can free the array a getenv on another thread is reading (a
renderer worker, a Vulkan driver thread, an SDL thread, the log file's
thread). The boundary is the first thread the process starts: the log
file's pump thread, started by openpete_log_file_open after
openpete_boot_environment in game_main and in the launcher's pick
(game_pick.cpp). Every write runs before it. A variable the program sets
after it (a live registry row, the identified config stage's [env]
winners, the variables --freecam-pose, --freecam-path and --player-pose
stand for) is a slot of core/host/env_rows.c (op_envrow_publish,
op_envrow_set), read through op_envrow_get.

Writes. A write is a call of setenv, unsetenv, putenv, _putenv, _putenv_s,
_wputenv, _wputenv_s, SetEnvironmentVariable[A|W], SDL_setenv_unsafe,
SDL_unsetenv_unsafe or portable_setenv. A write is refused unless the
function whose body holds it is a BOOT entry: a (file, function) pair with
the reason the function runs before the first thread, or writes nothing
when it runs again later. A BOOT entry whose function holds no write is
refused, so the list holds only live exceptions. A declaration or
definition of a listed name is not a call.

Reads. A call of getenv, std::getenv, SDL_getenv or SDL_getenv_unsafe whose
argument is a string literal starting with OPENPETE_ is refused unless its
file is a READ entry: a value the config stage or a flag published lives in
the store, not in the process environment, so such a read misses it. Read
the variable with op_envrow_get. A read through a variable argument is not
judged.

Scope: C and C++ sources under core/ and games/, generated directories and
the decomp checkouts (games/<game>/<game>/) excluded. tests/ is out of
scope: a test process sets its environment in its own main before the code
under test starts its threads. Comments are ignored; string literals and
preprocessor lines are ignored for writes and read for reads.

Run:
  python3 scripts/fences/env_write_guard.py tree [root]   every source (build target)
  python3 scripts/fences/env_write_guard.py hook          the staged sources, read from the index
Exit: 0 clean, 66 a refused write or read or a stale BOOT or READ entry, 65
VACUOUS (tree mode found no write at all).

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

READ_CALL = re.compile(r"(?<![\w.>])(?:std\s*::\s*)?(getenv|SDL_getenv|SDL_getenv_unsafe)\s*\(\s*\"OPENPETE_")

# (file, function) -> why the function writes the environment before the
# first thread starts, or writes nothing when it runs later.
BOOT = {
    ("core/config/config.c", "openpete_config_export_env"):
        "called by openpete_boot_environment, after the first game-neutral parse and before the "
        "log file's thread, the launcher's window and device and any other thread; a later call "
        "writes nothing",
    ("core/config/surface_dump.c", "scrub_environment"):
        "OPENPETE_SURFACE_DUMP's selfcheck, first in openpete_game_main before any config "
        "layer or thread; the process exits after it",
    ("core/launcher/launcher_return.cpp", "capture_entry"):
        "openpete_launcher_return_arm, the first call in main, before any other thread",
    ("core/record/bugreport_replay.c", "rp_setenv"):
        "openpete_bugreport_replay_prepare in main, before the game is picked and before "
        "any thread",
    ("core/rhi/rhi_vulkan.c", "rhi_loader_env_prepare"):
        "called by openpete_boot_environment and by the RHI smoke tool's main before any thread "
        "and before anything loads the Vulkan loader; writes nothing once the variable is set",
    ("core/runtime/run.c", "headless_disable_session_bus_autolaunch"):
        "called only by openpete_boot_environment, before any thread and before SDL_Init; writes "
        "nothing once the address is set",
}

# file -> why it reads an OPENPETE_* variable from the process environment.
READ = {}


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


def strip_comments(text):
    """Blank out comments, keeping string literals, line breaks and offsets."""
    def keep(m):
        return m.group(0) if m.group(0)[0] in "\"'" else re.sub(r"[^\n]", " ", m.group(0))
    pat = re.compile(r"/\*.*?\*/|//[^\n]*|\"(?:\\.|[^\"\\\n])*\"|'(?:\\.|[^'\\\n])*'", re.S)
    return pat.sub(keep, text)


def scan(rel, text):
    """[(function, line, call)] of a source: every write inside a function body."""
    code = strip_code(text)
    found = []
    for name, start, end in bodies(code):
        for m in CALL.finditer(code, start, end):
            line = code.count("\n", 0, m.start()) + 1
            found.append((name.split("::")[-1], line, m.group(1)))
    return found


def scan_reads(text):
    """[(line, call)] of a source: every read of an OPENPETE_* string literal."""
    code = strip_comments(text)
    return [(code.count("\n", 0, m.start()) + 1, m.group(1)) for m in READ_CALL.finditer(code)]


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


def check(sources, boot=None, whole_tree=True, read=None):
    """(refusals, writes, files) over (rel, text) sources against the BOOT and READ entries; stale entries are refused only over the whole tree."""
    boot = BOOT if boot is None else boot
    read = READ if read is None else read
    refused, used, used_read, writes, files = [], set(), set(), 0, 0
    for rel, text in sources:
        files += 1
        for fn, line, call in scan(rel, text):
            writes += 1
            if (rel, fn) in boot:
                used.add((rel, fn))
            else:
                refused.append("%s:%d: %s() in %s, which is not a BOOT entry: a write after a thread "
                               "starts can free the environ array a getenv walks; publish the value "
                               "through op_envrow_publish or op_envrow_set, or add a function that "
                               "runs before the first thread with its reason" % (rel, line, call, fn))
        for line, call in scan_reads(text):
            if rel in read:
                used_read.add(rel)
            else:
                refused.append("%s:%d: %s() of an OPENPETE_* variable: a value the config stage or a "
                               "flag published is in the variable store, not the process "
                               "environment; read it with op_envrow_get" % (rel, line, call))
    if whole_tree:
        for rel, fn in sorted(set(boot) - used):
            refused.append("%s: BOOT entry %s holds no environment write; delete the entry" % (rel, fn))
        for rel in sorted(set(read) - used_read):
            refused.append("%s: READ entry holds no OPENPETE_* getenv; delete the entry" % rel)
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
