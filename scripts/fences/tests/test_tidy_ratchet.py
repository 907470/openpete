#!/usr/bin/env python3
"""Tests for the clang-tidy ratchet (tidy_ratchet.py).

TextTest covers the clang-tidy text parser (a warning with an aliased
check list, a note, a compile error), the command rewrite (launcher,
-c, -o, the source dropped), row attribution (a header finding seen from
two entries counts once, an out-of-scope location is not counted, a
compile error is an ERROR not a row), the NOLINT escape and the -M
results taken from the warning ratchet's corpus of the same database. DecideTest
drives warning_ratchet.decide with the tidy row keys: a rise refuses, an
accepted rise carries its reason, only staged files' rows shrink. TsvTest
round-trips the baseline. ToolTest runs clang-tidy 14 under the
repository's .clang-tidy over a scratch TU holding one finding per
enabled family and reads each back as a row, and holds the dropped checks
(branch-clone, cert-err34-c) and the unchecked snprintf absent (the
control: the config enables and drops what it claims); skipped without clang-tidy-14.
SplitTest covers the hook's deferral of uncached header-reached entries
past its cap. CheckTest runs `baseline` then `check` over a scratch repository: the
clean tree passes, and a committed unchecked fseek refuses as a RISE.

Run: python3 scripts/fences/tests/test_tidy_ratchet.py
"""
import contextlib
import io
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

FENCES = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ROOT = os.path.dirname(os.path.dirname(FENCES))
sys.path.insert(0, FENCES)

import tidy_ratchet as tr  # noqa: E402
import warning_ratchet as wr  # noqa: E402

TIDY_TEXT = """\
/r/core/a.c:12:5: warning: the value returned by this function should be used [cert-err33-c]
/r/core/a.c:12:5: note: cast the expression to void to silence this warning
/r/core/h.h:3:20: warning: narrowing conversion from 'int' to 'short' [bugprone-narrowing-conversions,cppcoreguidelines-narrowing-conversions]
/r/third_party/x.h:9:1: warning: macro argument should be enclosed in parentheses [bugprone-macro-parentheses]
"""
ERR_TEXT = "/r/core/b.c:4:1: error: unknown type name 'foo' [clang-diagnostic-error]\n"


class Fake:
    def __init__(self, eid):
        self.id = eid


class TextTest(unittest.TestCase):
    def test_parse(self):
        d = tr.parse(TIDY_TEXT, "/r")
        self.assertEqual(len(d), 3)
        self.assertEqual(d[0]["check"], "cert-err33-c")
        self.assertEqual(d[1]["check"],
                         "bugprone-narrowing-conversions,cppcoreguidelines-narrowing-conversions")
        self.assertEqual((d[1]["path"], d[1]["line"], d[1]["col"]), ("/r/core/h.h", 3, 20))
        self.assertEqual(tr.parse(ERR_TEXT, "/r")[0]["sev"], "error")

    def test_flags(self):
        cc, flags = tr.entry_flags(["ccache", "/usr/bin/cc", "-DX", "-o", "o.o", "-c",
                                    "../core/a.c", "-MD"], "/r/build", "/r/core/a.c")
        self.assertEqual(cc, "/usr/bin/cc")
        self.assertEqual(flags, ["-DX"])

    def test_rows(self):
        results = {"a": {"diags": tr.parse(TIDY_TEXT, "/r"), "rc": 0, "tail": ""},
                   "b": {"diags": tr.parse(TIDY_TEXT, "/r")[1:2], "rc": 0, "tail": ""},
                   "e": {"diags": tr.parse(ERR_TEXT, "/r"), "rc": 1, "tail": ""}}
        counts, contrib, _, errors, n = tr.rows_of(
            [Fake("a"), Fake("b"), Fake("e")], results, "/r")
        hk = ("core/h.h", "bugprone-narrowing-conversions,cppcoreguidelines-narrowing-conversions",
              "narrowing conversion from 'int' to 'short'")
        self.assertEqual(counts[hk], 1)
        self.assertEqual(contrib[hk], {"a", "b"})
        self.assertNotIn("third_party/x.h", {k[0] for k in counts})
        self.assertIn("e", errors)
        self.assertEqual(len(counts), 2)
        self.assertEqual(n, 4)

    def test_nolint(self):
        lines = ["x(); // NOLINT",
                 "x(); // NOLINT(cert-err33-c)",
                 "x(); // NOLINT(cert-err33-c): best-effort log line",
                 "// NOLINTNEXTLINE(bugprone-branch-clone): two dispatch arms",
                 "// NOLINTEND(bugprone-branch-clone)",
                 "x(); // NOLINT(*): all"]
        out = tr.nolint_refusals(lines, "f.c", range(1, 7))
        self.assertEqual(len(out), 3)
        self.assertTrue(out[0].startswith("f.c:1:"))
        self.assertTrue(out[1].startswith("f.c:2:"))
        self.assertTrue(out[2].startswith("f.c:6:"))


    def test_share_deps_reads_the_warning_corpus_of_the_same_database(self):
        w = wr.Entry("linux-release|core/a.c|a.o", "core/a.c", "/r", "cc", [], "/r/core/a.c")
        w.deps, w.missing = ["/r/core/a.c", "/r/core/a.h"], []
        c = type("C", (), {"db_path": "/r/db.json", "entries": [w]})()
        mine = Fake("core/a.c|a.o")
        other = Fake("core/b.c|b.o")
        saved = dict(wr.CORPORA)
        wr.CORPORA.clear()
        wr.CORPORA["linux-release"] = c
        try:
            self.assertEqual(tr.share_deps([mine, other], "/r/db.json"), [other])
            self.assertEqual(mine.deps, w.deps)
            self.assertEqual(len(tr.share_deps([Fake("core/a.c|a.o")], "/r/other.json")), 1)
        finally:
            wr.CORPORA.clear()
            wr.CORPORA.update(saved)



class SplitTest(unittest.TestCase):
    """The hook's deferral: entries compiling a staged source and cached
    entries are always measured; uncached header-reached entries past the
    cap are deferred, and at or below it measured."""

    def setUp(self):
        self.d = tempfile.mkdtemp()
        self.c = type("C", (), {"version": "clang-tidy 14", "cfg_hash": "h",
                                "cache_dir": self.d, "hasher": wr.Hasher(self.d)})()
        self.c.entries = []
        for i in range(5):
            e = wr.Entry("core/s%d.c|o%d" % (i, i), "core/s%d.c" % i, "/r", "cc", [],
                         "/r/core/s%d.c" % i)
            e.deps = [e.src, "/r/core/h.h"]
            self.c.entries.append(e)
        self.all = {e.id for e in self.c.entries}
        self.staged = {"/r/core/s0.c", "/r/core/h.h"}

    def tearDown(self):
        shutil.rmtree(self.d)

    def cache(self, e):
        key = wr.cache_key(e, tr.cache_version(self.c), "s", self.c.hasher)
        os.makedirs(os.path.join(self.d, key[:2]), exist_ok=True)
        open(os.path.join(self.d, key[:2], key + ".json"), "w").close()

    def test_past_the_cap_defers_only_uncached_header_reached_entries(self):
        self.cache(self.c.entries[1])
        measure, deferred = tr.split_altered(self.c, self.all, self.staged, 2, "s")
        self.assertEqual(measure, {"core/s0.c|o0", "core/s1.c|o1"})
        self.assertEqual(deferred, {"core/s2.c|o2", "core/s3.c|o3", "core/s4.c|o4"})

    def test_at_the_cap_measures_every_altered_entry(self):
        self.cache(self.c.entries[1])
        measure, deferred = tr.split_altered(self.c, self.all, self.staged, 3, "s")
        self.assertEqual((measure, deferred), (self.all, set()))


K = ("core/a.c", "cert-err33-c", "the value returned by this function should be used")
H = ("core/h.h", "bugprone-branch-clone", "repeated branch body in conditional chain")


class DecideTest(unittest.TestCase):
    def test_rise_refused_and_accepted(self):
        v, _, bins = wr.decide({K: (1, "")}, {K: 2}, {K: {"a"}}, {"a"},
                               lambda k: True, lambda k: True, {}, lambda k: False)
        self.assertEqual(v, "REFUSED")
        self.assertEqual(bins["RISE"][0][2], 2)
        v, rows, _ = wr.decide({K: (1, "")}, {K: 2}, {K: {"a"}}, {"a"}, lambda k: True,
                               lambda k: True, {wr.key_text(K): "why"}, lambda k: False)
        self.assertEqual((v, rows[K]), ("PASS", (2, "why")))

    def test_only_staged_rows_shrink(self):
        staged = {"core/a.c"}
        v, rows, bins = wr.decide({K: (3, ""), H: (2, "")}, {K: 1}, {K: {"a"}}, {"a"},
                                  lambda k: True, lambda k: k[0] in staged, {},
                                  lambda k: False)
        self.assertEqual(v, "PASS")
        self.assertEqual(rows[K], (1, ""))
        self.assertEqual(rows[H], (2, ""))
        self.assertEqual(len(bins["SHRINKABLE"]), 1)


class TsvTest(unittest.TestCase):
    def test_round_trip(self):
        c = type("C", (), {"version": "clang-tidy 14.0.0", "cfg_hash": "abc"})()
        rows = {K: (2, ""), H: (1, "two dispatch arms")}
        head, back = tr.parse_tsv(tr.render_tsv(c, rows, "baseline", "f00"))
        self.assertEqual(back, rows)
        self.assertEqual(head["tool"], "clang-tidy 14.0.0")
        self.assertEqual(head["config"], ".clang-tidy abc")
        self.assertEqual(head["key-columns"], "3")


FIXTURE = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int f(int *p, int k) {
    char buf[8];
    memset(buf, sizeof buf, 0);
    snprintf(buf, sizeof buf, "%d", k);
    fseek(stdin, 0, SEEK_SET);
    if (k) { return *p + 1; } else { return *p + 1; }
}
int g(void) {
    int *q = NULL;
    return *q;
}
int h(const char *s) { return atoi(s); }
int m(int n) {
    char *b = malloc((size_t)n);
    if (!b) return 0;
    return n;
}
"""


@unittest.skipUnless(shutil.which("clang-tidy-14") or shutil.which("clang-tidy"),
                     "clang-tidy not installed")
class ToolTest(unittest.TestCase):
    def test_config_engages_each_family(self):
        try:
            tool, _ = tr.find_tool()
        except tr.Refusal as e:
            self.skipTest(str(e))
        d = tempfile.mkdtemp()
        try:
            os.makedirs(os.path.join(d, "core"))
            src = os.path.join(d, "core", "fx.c")
            with open(src, "w") as fh:
                fh.write(FIXTURE)
            e = tr.Entry("fx", "core/fx.c", d, "cc", ["-std=c11"], src, tool,
                         os.path.join(ROOT, tr.CONFIG), tr.header_filter(d))
            r = tr.measure(e)
            counts, _, _, errors, _ = tr.rows_of([e], {"fx": r}, d)
            self.assertEqual(errors, {})
            checks = {k[1] for k in counts}
            for want in ("bugprone-suspicious-memset-usage", "cert-err33-c",
                         "clang-analyzer-core.NullDereference", "clang-analyzer-unix.Malloc"):
                self.assertIn(want, checks)
            # Dropped checks stay dropped; cert-err33-c skips snprintf.
            for gone in ("bugprone-branch-clone", "cert-err34-c"):
                self.assertNotIn(gone, checks)
            self.assertEqual(sum(v for k, v in counts.items() if k[1] == "cert-err33-c"), 1)
        finally:
            shutil.rmtree(d)


CLEAN = r"""
#include <stdio.h>
int f(FILE *fp) {
    if (fseek(fp, 0, SEEK_END) != 0) return -1;
    return 0;
}
"""
UNCHECKED = CLEAN.replace("if (fseek(fp, 0, SEEK_END) != 0) return -1;",
                          "fseek(fp, 0, SEEK_END);")


@unittest.skipUnless(shutil.which("clang-tidy-14") or shutil.which("clang-tidy"),
                     "clang-tidy not installed")
class CheckTest(unittest.TestCase):
    """`check` over a scratch repository: a baseline of a clean TU passes,
    and the same TU with an unchecked fseek (a cert-err33-c row the
    baseline does not hold) committed refuses, naming the row."""

    def setUp(self):
        try:
            tr.find_tool()
        except tr.Refusal as e:
            self.skipTest(str(e))
        self.d = os.path.realpath(tempfile.mkdtemp())
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        os.makedirs(os.path.join(self.d, "core"))
        os.makedirs(os.path.join(self.d, "build"))
        shutil.copy(os.path.join(ROOT, tr.CONFIG), os.path.join(self.d, tr.CONFIG))
        self.src = os.path.join(self.d, "core", "a.c")
        self.db = os.path.join(self.d, "build", "compile_commands.json")
        with open(self.db, "w") as fh:
            fh.write('[{"directory": "%s", "file": "%s", "command": "cc -std=c11 -c %s -o a.o"}]'
                     % (os.path.join(self.d, "build"), self.src, self.src))
        with open(os.path.join(self.d, ".gitignore"), "w") as fh:
            fh.write("build/\n")
        self.write(CLEAN)
        self.git("init", "-q")
        self.git("config", "user.email", "t@example.invalid")
        self.git("config", "user.name", "t")
        self.git("add", ".gitignore", tr.CONFIG, "core/a.c")
        self.git("commit", "-q", "-m", "init")

    def tearDown(self):
        shutil.rmtree(self.d)

    def write(self, text):
        with open(self.src, "w") as fh:
            fh.write(text)

    def git(self, *args):
        subprocess.run(["git", "-C", self.d] + list(args), check=True, env=self.env,
                       capture_output=True)

    def run_mode(self, mode, *argv):
        out = io.StringIO()
        old = os.environ.get("OPENPETE_TIDY_DB")
        os.environ["OPENPETE_TIDY_DB"] = self.db
        try:
            with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
                try:
                    code = tr.dispatch(self.d, mode, [mode] + list(argv))
                except tr.Refusal as e:
                    print("REFUSED: %s" % e)
                    code = 1
        finally:
            if old is None:
                os.environ.pop("OPENPETE_TIDY_DB")
            else:
                os.environ["OPENPETE_TIDY_DB"] = old
        return code, out.getvalue()

    def test_clean_passes_and_a_reintroduced_finding_refuses(self):
        code, out = self.run_mode("baseline")
        self.assertEqual(code, 0, out)
        self.git("add", tr.TSV)
        self.git("commit", "-q", "-m", "baseline")
        code, out = self.run_mode("check")
        self.assertEqual(code, 0, out)
        self.assertIn("tidy-ratchet: PASS", out)
        self.write(UNCHECKED)
        self.git("add", "core/a.c")
        self.git("commit", "-q", "-m", "reintroduce")
        code, out = self.run_mode("check")
        self.assertEqual(code, 1, out)
        self.assertIn("RISE  core/a.c|cert-err33-c|", out)


if __name__ == "__main__":
    unittest.main()
