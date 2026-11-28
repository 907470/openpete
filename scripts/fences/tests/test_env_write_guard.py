#!/usr/bin/env python3
"""Tests for the environment-write fence (env_write_guard.py).

Planted refusals: each writer name called inside a function that is not a
BOOT entry (setenv, unsetenv, putenv, _putenv_s, SDL_setenv_unsafe,
SDL_unsetenv_unsafe, portable_setenv, std::setenv, a C++ method), a write
in a BOOT function's file but another function, and a stale BOOT entry.
Planted passes: a BOOT function's write, a write inside an extern "C" block
and a namespace of a BOOT function, a declaration and a definition of a
writer name, a writer name in a comment, a string and a preprocessor line,
and an identifier that only contains a writer name. The functions that
wrote the environment after the launcher's threads start (the config
stage's portable_setenv_soft, the option parser's flag_setenv and
env_freecam_pose_check, run_on_sim) are refused against the real BOOT
table. Reads: getenv, std::getenv, SDL_getenv and SDL_getenv_unsafe of an
OPENPETE_* literal, in a function and in a macro, are refused; a READ
entry's read, op_envrow_get, a variable argument, another name and a read
in a comment pass; a stale READ entry is refused. A root with no write is
VACUOUS; the tree under the repository passes.

Run: python3 scripts/fences/tests/test_env_write_guard.py
(rumble-guard: no-launch, wslenv-guard: no-launch)
"""
import os
import shutil
import sys
import tempfile
import unittest

FENCES = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = os.path.dirname(os.path.dirname(FENCES))
sys.path.insert(0, FENCES)

import env_write_guard as g  # noqa: E402

BOOT = {("core/a.c", "boot_fn"): "test boot function"}

BAD = {
    "setenv": "void f(void) { setenv(\"A\", \"1\", 1); }\n",
    "unsetenv": "static void f(int x) {\n  if (x) {\n    unsetenv(\"A\");\n  }\n}\n",
    "putenv": "void f(void) { putenv(s); }\n",
    "putenv_s": "void f(void) { _putenv_s(\"A\", \"\"); }\n",
    "sdl_set": "int f(void) OP_REQUIRES(sim) { SDL_setenv_unsafe(\"A\", \"1\", 1); return 0; }\n",
    "sdl_unset": "void f(void) { SDL_unsetenv_unsafe(\"A\"); }\n",
    "portable": "static int f(const knob_desc_t *k, const char *v) { return portable_setenv(k->env, v); }\n",
    "std": "void f() { std::setenv(\"A\", \"1\", 1); }\n",
    "method": "struct S { void set() { setenv(\"A\", \"1\", 1); } };\n",
    "after_table": "static const int t[] = { 1, 2 };\nvoid f(void) { setenv(\"A\", \"1\", 1); }\n",
}

GOOD = {
    "boot": "static void boot_fn(const char* v) {\n#ifdef _WIN32\n  _putenv_s(\"A\", v);\n#else\n"
            "  setenv(\"A\", v, 1);\n#endif\n}\n",
    "extern_c": "extern \"C\" {\nvoid boot_fn(void) { unsetenv(\"A\"); }\n}\n",
    "namespace": "namespace n {\nvoid boot_fn() { setenv(\"A\", \"1\", 1); }\n}\n",
    "decl": "int setenv(const char*, const char*, int);\nstatic int portable_setenv(const char* n, const char* v);\n",
    "comment": "void f(void) { /* setenv(\"A\", \"1\", 1) */ g(\"setenv(\"); }\n// unsetenv(x);\n",
    "preproc": "#define SETTER(k, v) setenv(k, v, 1)\nvoid f(void) { }\n",
    "contains": "void f(void) { my_setenv_count(); x.setenv(1); p->putenv(2); }\n",
}


OLD_WRITERS = {
    "core/config/config.c": "static int portable_setenv_soft(const char *k, const char *v) {\n"
                            "    return setenv(k, v ? v : \"\", 0);\n}\n",
    "core/config/options.c": "static void flag_setenv(const char* name, const char* v) {\n"
                             "    setenv(name, v, 1);\n}\n"
                             "static int env_freecam_pose_check(void) {\n"
                             "    unsetenv(\"OPENPETE_FREECAM_POSE\");\n    return 0;\n}\n",
    "core/runtime/run.c": "static int run_on_sim(const openpete_options_t* opts) OP_REQUIRES(sim) {\n"
                          "    SDL_setenv_unsafe(\"SDL_VIDEODRIVER\", \"dummy\", 1);\n    return 0;\n}\n",
}

READ_BAD = {
    "getenv": "static int f(void) { return getenv(\"OPENPETE_A\") != 0; }\n",
    "std": "int f() { const char* e = std::getenv( \"OPENPETE_A\"); return e != nullptr; }\n",
    "sdl": "int f(void) { return SDL_getenv(\"OPENPETE_A\") != NULL; }\n",
    "sdl_unsafe": "int f(void) { return SDL_getenv_unsafe(\"OPENPETE_A\") != NULL; }\n",
    "macro": "#define KNOB() getenv(\"OPENPETE_A\")\n",
}

READ_GOOD = {
    "store": "int f(void) { return op_envrow_get(\"OPENPETE_A\") != NULL; }\n",
    "variable": "int f(const char* n) { return getenv(n) != NULL; }\n",
    "other": "int f(void) { return getenv(\"HOME\") != NULL; }\n",
    "comment": "/* getenv(\"OPENPETE_A\") */\nint f(void) { return 0; } // getenv(\"OPENPETE_B\")\n",
}


def run(files, boot=BOOT, whole=True, read=None):
    """Refusals and write count of the fence over {rel: text}."""
    refused, writes, _ = g.check(sorted(files.items()), boot=boot, whole_tree=whole, read=read or {})
    return refused, writes


class EnvWriteGuardTest(unittest.TestCase):
    def test_refused(self):
        for name, text in BAD.items():
            with self.subTest(name=name):
                refused, writes = run({"core/b.c": text}, whole=False)
                self.assertEqual(writes, 1, name)
                self.assertEqual(len(refused), 1, (name, refused))
                self.assertIn("not a BOOT entry", refused[0])

    def test_other_function_in_boot_file(self):
        refused, _ = run({"core/a.c": "void boot_fn(void) { setenv(\"A\", \"1\", 1); }\n"
                                      "void later(void) { setenv(\"A\", \"2\", 1); }\n"})
        self.assertEqual(len(refused), 1, refused)
        self.assertIn("in later", refused[0])

    def test_passes(self):
        for name, text in GOOD.items():
            with self.subTest(name=name):
                files = {"core/a.c": text}
                refused, _ = run(files, whole=False)
                self.assertEqual(refused, [], (name, refused))

    def test_boot_writes_counted(self):
        refused, writes = run({"core/a.c": GOOD["boot"]})
        self.assertEqual((refused, writes), ([], 2))

    def test_stale_entry(self):
        refused, _ = run({"core/a.c": "void boot_fn(void) { }\n"})
        self.assertEqual(len(refused), 1, refused)
        self.assertIn("holds no environment write", refused[0])

    def test_old_writers_refused(self):
        refused, writes, _ = g.check(sorted(OLD_WRITERS.items()), whole_tree=False)
        self.assertEqual((writes, len(refused)), (4, 4), refused)
        for fn in ("portable_setenv_soft", "flag_setenv", "env_freecam_pose_check", "run_on_sim"):
            self.assertTrue(any("in %s," % fn in r for r in refused), (fn, refused))

    def test_reads_refused(self):
        for name, text in READ_BAD.items():
            with self.subTest(name=name):
                refused, _ = run({"core/b.c": text}, whole=False)
                self.assertEqual(len(refused), 1, (name, refused))
                self.assertIn("read it with op_envrow_get", refused[0])

    def test_reads_pass(self):
        for name, text in READ_GOOD.items():
            with self.subTest(name=name):
                refused, _ = run({"core/b.c": text}, whole=False)
                self.assertEqual(refused, [], (name, refused))
        refused, _ = run({"core/b.c": READ_BAD["getenv"]}, whole=False, read={"core/b.c": "test"})
        self.assertEqual(refused, [])

    def test_stale_read_entry(self):
        refused, _ = run({"core/a.c": GOOD["boot"], "core/b.c": READ_GOOD["store"]},
                         read={"core/b.c": "test"})
        self.assertEqual(len(refused), 1, refused)
        self.assertIn("READ entry", refused[0])

    def test_vacuous_and_tree(self):
        tmp = tempfile.mkdtemp()
        try:
            os.makedirs(os.path.join(tmp, "core"))
            with open(os.path.join(tmp, "core", "x.c"), "w") as fh:
                fh.write("void f(void) { }\n")
            self.assertEqual(g.main(["env_write_guard.py", "tree", tmp]), 65)
            with open(os.path.join(tmp, "core", "x.c"), "w") as fh:
                fh.write("void f(void) { setenv(\"A\", \"1\", 1); }\n")
            self.assertEqual(g.main(["env_write_guard.py", "tree", tmp]), 66)
        finally:
            shutil.rmtree(tmp)
        self.assertEqual(g.main(["env_write_guard.py", "tree", REPO]), 0)


if __name__ == "__main__":
    unittest.main()
