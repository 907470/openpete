#!/usr/bin/env python3
"""Fence: clang-tidy bug-class ratchet.

Every finding clang-tidy reports under the repository's .clang-tidy (the
bugprone-*, cert-err33-c/err34-c and clang-analyzer core/unix/security
classes it enables) in the project's scope is a row of
baselines/tidy/linux-release.tsv, headed by the clang-tidy version and the
config file's content hash. A row may only shrink.

Measurement runs clang-tidy over every in-scope entry of the linux-release
compile database with the entry's own flags (the compiler, -c, -o <obj> and
the source removed; -Wno-unknown-warning-option added for the GCC-only
options), `--config-file=<root>/.clang-tidy`, a header filter of the scope
roots and `--quiet`. Every run is under LC_ALL=C.

Rows. A row is (file, check, normalised message): the message keeps its
quoted identifiers, every digit run becomes N, the [check] suffix is
dropped; check is the bracketed list as clang-tidy prints it (an aliased
check names every alias). A row's count is the number of distinct
(file, line, column) locations over every entry: a finding in a header
counts once however many TUs include it. A finding located outside the
scope (a third-party or system header) is not counted.

Cache. One result per entry under <build dir>/tidy-ratchet/, keyed by the
clang-tidy version, the config hash, this script's content, the command
(build-id defines reduced to their length) and the content hash of the
entry's -M -MG dependency set (warning_ratchet's Hasher and cache layout).
Only entries whose key misses run clang-tidy.

Modes:
  hook              git pre-commit, run by `warning_ratchet.py hook` in its
                    process after its own hook, reusing its -M results for
                    the linux-release database (share_deps); run alone it
                    makes its own -M pass. Runs when an in-scope source or header,
                    .clang-tidy or this fence is staged. An entry is
                    altered when its dependency set holds a staged path
                    (every entry, when .clang-tidy or this fence is staged).
                    An altered entry compiling a staged source, or with a
                    cached result, is measured; the uncached entries reached
                    only through a staged header or fence file are measured
                    when at most OPENPETE_TIDY_HOOK_REACH_MAX (default 48),
                    else all DEFERRED to `ctest -L tidy`, and a staged
                    header's rows then do not shrink.
                    A rise in a row an altered entry produces is refused; a
                    rise only unaltered entries produce is INHERITED. Only
                    staged files' rows shrink; the hook writes and stages
                    the baseline.
  check [--ctest]   the CMake target tidy_ratchet and the ctest label
                    `tidy` (not in ALL: a cold run is minutes of
                    clang-tidy). The whole corpus against HEAD's baseline,
                    over entries whose dependencies are clean against HEAD;
                    any rise or new key refuses. Never builds or stages.
                    64 = SKIP (no database) under --ctest.
  check --armed     exit 1 unless the tracked pre-commit hook calls
                    warning_ratchet.py hook (which runs this fence) and the
                    baselines' merge driver is configured.
  tighten [--accept <key> "<reason>"]...
                    lowers rows to the measured counts; a rise or new key
                    is kept out unless named by --accept (key: the row's
                    file|check|detail), whose reason is written in the row.
  baseline          recapture on a tree clean against HEAD (a clang-tidy
                    version or .clang-tidy change); commit the file alone.

Escape: `// NOLINT(<check>): <reason>`, `// NOLINTNEXTLINE(<check>):
<reason>` or `// NOLINTBEGIN(<check>): <reason>` ... `// NOLINTEND(<check>)`.
A NOLINT form without a check list, or without a reason after it, is
refused on a line the commit adds and by `check` anywhere in scope.

Bins: ERROR (a TU clang-tidy could not parse: its findings after the error
are lost and would read as retirements): refuses; DIRTY-DEP (an unstaged
or untracked path an altered entry reads) and DIRTY-HEADER (a staged path
with unstaged hunks): the hook refuses; VACUOUS (no entry measured; for
`check`, no measured entry clean against HEAD): refuses; MISSING-INPUT
(a generated header absent): the hook, tighten and baseline build
openpete_generated_headers; `check` refuses.

Environment:
  OPENPETE_TIDY_DB          compile database (default
                            build/linux-release/compile_commands.json).
  OPENPETE_TIDY_JOBS        parallel clang-tidy runs (default half the CPUs,
                            at most 16; the hook: a quarter of the CPUs).
  OPENPETE_TIDY_HOOK_REACH_MAX
                            the hook's cap on uncached header-reached entries
                            (default 48).
  OPENPETE_TIDY_ACCEPT="<reason>"
                            the hook accepts every refused rise of this
                            commit with the reason.
  OPENPETE_FENCE_NO_BUILD=1 refuse MISSING-INPUT instead of building.
  OPENPETE_NO_COMMITS=1     `check --armed` passes unarmed.
"""
import hashlib
import os
import re
import shlex
import shutil
import subprocess
import sys
import time

import ratchet_lib as lib
import ratchet_tsv_merge as tsv_merge
import warning_ratchet as wr
from ratchet_lib import Refusal, say, git, is_header, head_sha

SCRIPT = "tidy_ratchet.py"
TOOL_MAJOR = 14
CONFIG = ".clang-tidy"
SCOPE_ROOTS = ("core/", "games/", "tests/")
TSV = "baselines/tidy/linux-release.tsv"
CACHE_DIR = "tidy-ratchet"
COLUMNS = ["file", "check", "detail", "count", "accepted"]
KEY_COLUMNS = 3
# The hook's cap on uncached entries reached only through staged headers: a
# TU costs about 4.9 s of clang-tidy CPU (548 s for 677 TUs at 6 jobs), so 48
# runs in about 60 s at 4 jobs (nproc / 4 on 16 cores).
HOOK_REACH_MAX = 48
FENCE = lib.Fence("tidy-ratchet", SCRIPT, TSV, SCOPE_ROOTS, "OPENPETE_TIDY_DB")
in_scope = FENCE.in_scope
FENCE_FILES = ("scripts/fences/" + SCRIPT, "scripts/fences/ratchet_lib.py",
               "scripts/fences/warning_ratchet.py", CONFIG)

DIAG = re.compile(r"^(.+?):(\d+):(\d+): (warning|error|fatal error): (.*?)"
                  r"(?: \[([\w.,+-]+)\])?$")
NOLINT = re.compile(r"\bNOLINT(NEXTLINE|BEGIN|END)?\b(\([^)]*\))?(.*)")
NOLINT_REASON = re.compile(r"^\s*:\s*\S")


# --------------------------------------------------------------------------
# The tool and its configuration
# --------------------------------------------------------------------------
def find_tool():
    """-> (path, version text) of clang-tidy at TOOL_MAJOR."""
    for name in ("clang-tidy-%d" % TOOL_MAJOR, "clang-tidy"):
        path = shutil.which(name)
        if not path:
            continue
        out = subprocess.run([path, "--version"], capture_output=True,
                             text=True).stdout
        m = re.search(r"version (\d+)\.(\d+)\.(\d+)", out)
        if m and int(m.group(1)) == TOOL_MAJOR:
            return path, "clang-tidy %s" % ".".join(m.groups())
    raise Refusal("clang-tidy-%d not found. Install: sudo apt install "
                  "clang-tidy-%d" % (TOOL_MAJOR, TOOL_MAJOR))


def config_hash(root):
    try:
        with open(os.path.join(root, CONFIG), "rb") as fh:
            return hashlib.sha1(fh.read()).hexdigest()[:12]
    except OSError:
        raise Refusal("%s is missing at the repository root" % CONFIG)


def header_filter(root):
    """The -header-filter regex: in-scope roots under this checkout."""
    return "^%s/(%s)" % (re.escape(os.path.realpath(root)),
                         "|".join(r.rstrip("/") for r in SCOPE_ROOTS))


# --------------------------------------------------------------------------
# Entries and measurement
# --------------------------------------------------------------------------
class Entry(wr.Entry):
    """One clang-tidy run: the entry's own flags, the GCC driver for -M."""

    def __init__(self, eid, rel, directory, cc, flags, src, tool, cfg, hfilter):
        wr.Entry.__init__(self, eid, rel, directory, cc, flags, src)
        self.tool, self.cfg, self.hfilter = tool, cfg, hfilter

    def tidy(self):
        return ([self.tool, "--config-file=" + self.cfg,
                 "-header-filter=" + self.hfilter, "--quiet", self.src, "--"]
                + self.flags + ["-Wno-unknown-warning-option"])


def entry_flags(toks, directory, src):
    """-> (compiler, flags) of a database command: a launcher (ccache)
    dropped, -c, -o <obj>, dependency-file options and the source removed."""
    toks = list(toks)
    while toks and os.path.basename(toks[0]) in ("ccache", "sccache"):
        toks = toks[1:]
    out, skip = [], 0
    for t in toks[1:]:
        if skip:
            skip -= 1
        elif t in ("-o", "-MF", "-MT", "-MQ"):
            skip = 1
        elif t in ("-c", "-MD", "-MMD"):
            pass
        elif not t.startswith("-") and os.path.normpath(os.path.join(directory, t)) == src:
            pass
        else:
            out.append(t)
    return toks[0], out


def db_entries(root, path, tool, cfg):
    out = []
    hf = header_filter(root)
    for rel, e in lib.db_entries(root, path, FENCE):
        toks = e.get("arguments") or shlex.split(e["command"])
        src = os.path.normpath(os.path.join(e["directory"], e["file"]))
        obj = next((toks[i + 1] for i, t in enumerate(toks[:-1]) if t == "-o"), "")
        cc, flags = entry_flags(toks, e["directory"], src)
        out.append(Entry("%s|%s" % (rel, obj), rel, e["directory"], cc, flags, src,
                         tool, cfg, hf))
    return out


def parse(stdout, directory):
    """-> [diagnostic dict] (sev, path absolute, line, col, msg, check) of
    clang-tidy output; notes are skipped."""
    out = []
    for line in stdout.splitlines():
        m = DIAG.match(line)
        if not m:
            continue
        out.append({"sev": "error" if "error" in m.group(4) else "warning",
                    "path": os.path.normpath(os.path.join(directory, m.group(1))),
                    "line": int(m.group(2)), "col": int(m.group(3)),
                    "msg": m.group(5), "check": m.group(6) or ""})
    return out


def measure(e):
    """-> {diags, rc, tail} of one clang-tidy run."""
    rc, out, err = wr.run(e.tidy(), e.dir)
    return {"diags": parse(out, e.dir), "rc": rc,
            "tail": err.strip()[-600:] if rc else ""}


def rows_of(entries, results, root):
    """-> (counts {key: count}, contributors {key: set(entry id)},
    locations {key: set(location)}, errors {entry id: [text]}, findings read)."""
    locs, contrib, errors = {}, {}, {}
    n = 0
    for e in entries:
        r = results.get(e.id)
        if r is None:
            continue
        for d in r["diags"]:
            rel = os.path.relpath(d["path"], root)
            if d["sev"] == "error" or d["check"].startswith("clang-diagnostic-error"):
                errors.setdefault(e.id, []).append("%s:%d:%d: %s" % (
                    rel, d["line"], d["col"], d["msg"]))
                continue
            n += 1
            if rel.startswith("..") or not in_scope(rel) or not d["check"]:
                continue
            key = (rel, d["check"], wr.normalise(d["msg"]))
            locs.setdefault(key, set()).add((rel, d["line"], d["col"]))
            contrib.setdefault(key, set()).add(e.id)
        if r["rc"] and e.id not in errors and not r["diags"]:
            errors.setdefault(e.id, []).append("clang-tidy rc %d: %s" % (r["rc"], r["tail"]))
    return {k: len(v) for k, v in locs.items()}, contrib, locs, errors, n


class Corpus:
    pass


def share_deps(entries, db_path):
    """Copy the -M result of the warning ratchet's corpus of the same
    database, loaded earlier in this process (wr.CORPORA), onto the entries
    with the same source and object. -> the entries left without one."""
    want = os.path.realpath(db_path)
    shared = {}
    for c in wr.CORPORA.values():
        if os.path.realpath(c.db_path) != want:
            continue
        for e in c.entries:
            shared[e.id.split("|", 1)[1]] = e
    todo = []
    for e in entries:
        s = shared.get(e.id)
        if s is None:
            todo.append(e)
        else:
            e.deps, e.missing, e.dep_error = s.deps, s.missing, s.dep_error
    return todo


def load_corpus(root, db_path, jobs):
    """Entries and their -M pass; the pass runs only for entries the
    warning ratchet's corpus in this process does not cover. -> Corpus."""
    c = Corpus()
    c.db_path = db_path
    FENCE.config = lib.read_configuration(root, db_path)
    c.config = FENCE.config
    tool, c.version = find_tool()
    c.cfg_hash = config_hash(root)
    t0 = time.time()
    c.entries = db_entries(root, db_path, tool, os.path.join(root, CONFIG))
    if not c.entries:
        raise Refusal("VACUOUS: the database holds no in-scope entry")
    todo = share_deps(c.entries, db_path)
    c.shared = len(c.entries) - len(todo)
    if todo:
        wr.dep_pass(todo, jobs)
    c.t_dep = time.time() - t0
    c.missing = sorted({d for e in c.entries for d in e.missing})
    c.dep_errors = [e for e in c.entries if e.dep_error]
    c.hasher = wr.Hasher(root)
    c.cache_dir = os.path.join(os.path.dirname(os.path.abspath(db_path)), CACHE_DIR)
    return c


def ready_corpus(root, db_path, jobs, build):
    held = []

    def probe():
        held[:] = [load_corpus(root, db_path, jobs)]
        return held[0].missing, []
    _, note = lib.ensure_inputs(FENCE, "linux-release", db_path, probe, build=build)
    return held[0], note


def script_hash():
    """-> the content hash of this script, a part of every cache key."""
    with open(os.path.abspath(__file__), "rb") as fh:
        return hashlib.sha1(fh.read()).hexdigest()


def cache_version(c):
    return "%s cfg %s" % (c.version, c.cfg_hash)


def cached(c, e, shash):
    """Whether entry e's result is in the cache under its current key."""
    key = wr.cache_key(e, cache_version(c), shash, c.hasher)
    return os.path.isfile(os.path.join(c.cache_dir, key[:2], key + ".json"))


def split_altered(c, altered, staged_abs, cap, shash):
    """-> (ids to measure, ids deferred) of the hook's altered entries.
    An entry compiling a staged source is always measured, as is every
    entry with a cached result. The entries reached only through a staged
    header (or the fence) and absent from the cache are measured when they
    number at most cap, else every one of them is deferred."""
    cold = {e.id for e in c.entries if e.id in altered and e.src not in staged_abs
            and not e.dep_error and not cached(c, e, shash)}
    if len(cold) <= cap:
        return set(altered), set()
    return set(altered) - cold, cold


def measure_corpus(c, root, jobs, ids=None):
    """Measure every entry (those in ids, when given), then the rows."""
    t0 = time.time()
    todo = [e for e in c.entries if ids is None or e.id in ids]
    c.results, c.compiled, c.hits = wr.measure_all(
        todo, c.cache_dir, cache_version(c), script_hash(),
        c.hasher, jobs, measure_fn=measure)
    c.t_measure = time.time() - t0
    c.after, c.contrib, c.locs, c.errors, c.ndiag = rows_of(todo, c.results, root)


def engagement(c, rows, decided):
    lib.report_engagement(FENCE, [("linux-release", [
        ("entries", len(c.entries)), ("measured", c.compiled), ("cache hits", c.hits),
        ("findings read", c.ndiag), ("rows", rows), ("rows decided", decided),
        ("-M shared %d, -M pass %.1f s, clang-tidy %.1f s" % (c.shared, c.t_dep, c.t_measure),
         "")])])


def failures(c):
    out = ["ERROR      %s: %s" % (eid, x) for eid, xs in sorted(c.errors.items())
           for x in xs[:3]]
    out += ["STALE-DB   %s: the -M pass failed: %s" % (e.id, e.dep_error)
            for e in c.dep_errors]
    return out


# --------------------------------------------------------------------------
# Baseline TSV
# --------------------------------------------------------------------------
def parse_tsv(text):
    head = lib.parse_header(text)
    rows = {}
    for cols in lib.parse_rows(text, 4):
        if cols[0] == "file":
            continue
        rows[tuple(cols[:3])] = (int(cols[3]), cols[4] if len(cols) > 4 else "")
    return head, rows


def render_tsv(c, rows, written_by, sha):
    out = ["# tidy ratchet baseline: clang-tidy findings of the linux-release "
           "database (scripts/fences/%s)" % SCRIPT,
           "# tool: " + c.version,
           "# config: %s %s" % (CONFIG, c.cfg_hash),
           "# key-columns: %d" % KEY_COLUMNS,
           "# written-by: " + written_by, "# head: " + sha, "\t".join(COLUMNS)]
    for key in sorted(rows):
        count, reason = rows[key]
        out.append("\t".join(list(key) + [str(count), reason]))
    return "\n".join(out) + "\n"


def check_version(c, head):
    want = (c.version, "%s %s" % (CONFIG, c.cfg_hash))
    have = (head.get("tool"), head.get("config"))
    if have != want:
        raise Refusal("the baseline was captured under %s / %s; this run is %s / %s. "
                      "Recapture on a tree clean against HEAD: `tidy_ratchet.py "
                      "baseline`, and commit it with the %s change."
                      % (have + want + (CONFIG,)))


# --------------------------------------------------------------------------
# The NOLINT escape
# --------------------------------------------------------------------------
def nolint_refusals(lines, path, numbers):
    """-> refusals of NOLINT comments on the given line numbers that name no
    check list or carry no `: <reason>` (NOLINTEND needs neither reason)."""
    out = []
    for n in numbers:
        if not 0 < n <= len(lines):
            continue
        for m in NOLINT.finditer(lines[n - 1]):
            kind, checks, rest = m.group(1) or "", m.group(2), m.group(3)
            if not checks or checks.strip("() ") in ("", "*"):
                out.append("%s:%d: NOLINT%s without a check list" % (path, n, kind))
            elif kind != "END" and not NOLINT_REASON.match(rest):
                out.append("%s:%d: NOLINT%s%s without `: <reason>`" % (path, n, kind, checks))
    return out


def nolint_scan(root):
    out = []
    for rel in sorted(lib.present_scope_files(root, FENCE)):
        lines = wr.read_lines(root, rel)
        hits = [i + 1 for i, s in enumerate(lines) if "NOLINT" in s]
        out += nolint_refusals(lines, rel, hits)
    return out


def print_rise(c, bins):
    for t, b, a in bins["RISE"]:
        say("    RISE  %s  %s -> %d" % (t, "-" if b is None else b, a))
        key = tuple(t.split("|", 2))
        for loc in sorted(c.locs.get(key, ()))[:6]:
            say("          at %s:%d:%d" % loc)


# --------------------------------------------------------------------------
# Modes
# --------------------------------------------------------------------------
def db_path_of(root):
    return os.environ.get(FENCE.db_env) or os.path.join(root, lib.DB_DEFAULT)


def hook_reach_max():
    """-> the hook's cap on uncached entries reached only through staged
    headers (OPENPETE_TIDY_HOOK_REACH_MAX, default HOOK_REACH_MAX)."""
    try:
        return max(0, int(os.environ.get("OPENPETE_TIDY_HOOK_REACH_MAX", HOOK_REACH_MAX)))
    except ValueError:
        return HOOK_REACH_MAX


def mode_hook(root):
    lib.refuse_temporary_index()
    changes, base = lib.staged_changes(root)
    staged = [b or a for s, a, b in changes if s != "D"]
    deleted = {a for s, a, b in changes if s == "D"}
    renames = {a: b for s, a, b in changes if s == "R"}
    scope = [p for p in staged + list(deleted) + list(renames) if in_scope(p)]
    fence_staged = any(p in FENCE_FILES for p in staged)
    staged_text = lib.staged_tsv(root, TSV, changes)
    if not scope and not fence_staged:
        lib.reset_stale_hook_tsv(root, FENCE, staged_text)
        return 0
    unstaged = set(git(root, "diff", "--name-only").stdout.split("\n"))
    bad = sorted(p for p in staged if p in unstaged and (in_scope(p) or p in FENCE_FILES))
    if bad:
        raise Refusal("DIRTY-HEADER: staged with unstaged hunks: %s" % ", ".join(bad))
    hunks = lib.added_ranges(lib.diff_hunks(root, base, [p for p in staged if in_scope(p)]))
    nol = []
    for path, ranges in hunks.items():
        nol += nolint_refusals(wr.read_lines(root, path),
                               path, [n for a, b in ranges for n in range(a, b + 1)])
    if nol:
        raise Refusal("NOLINT escapes:\n    " + "\n    ".join(nol))
    t0 = time.time()
    jobs = lib.jobs("OPENPETE_TIDY_JOBS", max(1, (os.cpu_count() or 4) // 4))
    db_path = lib.linux_db(root, FENCE)
    c, note = ready_corpus(root, db_path, jobs, True)
    staged_abs = {os.path.normpath(os.path.join(root, p)) for p in staged}
    altered = ({e.id for e in c.entries} if fence_staged else
               {e.id for e in c.entries if staged_abs & set(e.deps)})
    dirty = wr.dirty_set(root)
    dirty_abs = {os.path.normpath(os.path.join(root, p)): p for p in dirty}
    dirty_dep = sorted({dirty_abs[d] for e in c.entries if e.id in altered
                        for d in e.deps if d in dirty_abs and dirty_abs[d] not in staged})
    if dirty_dep:
        raise Refusal("DIRTY-DEP: entries this commit alters read unstaged or untracked "
                      "files: %s. Stage or stash them." % ", ".join(dirty_dep[:10]))
    cap = hook_reach_max()
    altered, deferred = split_altered(c, altered, staged_abs, cap, script_hash())
    measure_corpus(c, root, jobs, ids=altered)
    if staged_text is not None and lib.parse_header(staged_text).get("written-by") in (
            "tighten", "baseline"):
        source, (head, before_all) = "staged", parse_tsv(staged_text)
    else:
        htext = lib.head_tsv(root, TSV)
        if htext is None:
            raise Refusal("no %s in HEAD or the index. Run `tidy_ratchet.py baseline` "
                          "on a tree clean against HEAD and commit it." % TSV)
        source, (head, before_all) = "HEAD", parse_tsv(htext)
    check_version(c, head)
    before_all = {((renames.get(k[0], k[0]),) + k[1:]): v for k, v in before_all.items()}
    held = {k: v for k, v in before_all.items() if c.config.out_of_config(k[0])}
    before = {k: v for k, v in before_all.items() if k not in held}
    staged_set = set(staged) | deleted
    accept = lib.accept_reason("OPENPETE_TIDY_ACCEPT")
    # Rows are decided only where the altered entries' measurement is complete:
    # a staged file's rows (every entry reading it is altered), and rises.
    # With entries deferred a staged header's rows are seen from part of its
    # includers and do not shrink.
    def shrink(k):
        return k[0] in staged_set and not (deferred and is_header(k[0]))
    verdict, rows, bins = wr.decide(
        before, c.after, c.contrib, altered,
        decidable=lambda k: True, shrink=shrink,
        accept={}, retire_missing=lambda k: k[0] in deleted)
    if verdict == "REFUSED" and accept:
        accept_map = {t: accept for t, _, _ in bins["RISE"]}
        verdict, rows, bins = wr.decide(
            before, c.after, c.contrib, altered, lambda k: True,
            shrink, accept_map, lambda k: k[0] in deleted)
    rows.update(held)
    say("tidy-ratchet: baseline source %s, %d altered entries%s" % (
        source, len(altered), "; " + note if note else ""))
    engagement(c, len(c.after), len(c.after.keys() | before.keys()))
    lib.print_bins({k: v for k, v in bins.items() if k not in ("RISE", "SHRINKABLE")})
    if deferred:
        say("tidy-ratchet: DEFERRED %d uncached entries reached only through staged headers "
            "(over the cap of %d); `ctest -L tidy` decides them." % (len(deferred), cap))
    fails = failures(c)
    rc = 0
    if fails:
        say("tidy-ratchet: %d TU failure line(s):" % len(fails))
        for f in fails[:20]:
            say("    " + f)
        rc = 1
    if verdict == "REFUSED":
        say("tidy-ratchet: REFUSED  rises in rows an altered entry produces:")
        print_rise(c, bins)
        say("  Fix the finding; or `// NOLINT(<check>): <reason>` on its line; or "
            "OPENPETE_TIDY_ACCEPT=\"<reason>\" git commit ... for a false positive "
            "that no NOLINT can carry.")
        rc = 1
    if c.compiled + c.hits == 0 and altered:
        raise Refusal("VACUOUS: zero entries measured")
    if not altered and deferred:
        say("tidy-ratchet: DEFERRED (%.1f s): no entry measured" % (time.time() - t0))
        return 0
    if rc:
        say("tidy-ratchet: REFUSED (%.1f s)" % (time.time() - t0))
        return 1
    # Unchanged rows keep the source file as it is: a staged tighten or
    # baseline file keeps its written-by line, so the next hook still reads it.
    if rows != before_all:
        lib.write_staged(root, TSV, render_tsv(c, rows, "hook", head_sha(root)),
                         staged_text)
    say("tidy-ratchet: PASS (%.1f s)" % (time.time() - t0))
    return 0


def corpus_for(root, ctest, mode):
    db_path = db_path_of(root)
    if not os.path.isfile(db_path):
        if not ctest and mode != "check":
            raise Refusal("VACUOUS: no compile database at %s. Run: %s"
                          % (db_path, lib.CONFIGURE))
        say("tidy-ratchet: SKIP: no compile database at %s" % db_path)
        sys.exit(64 if ctest else 0)
    if mode != "check":
        FENCE.config = lib.read_configuration(root, db_path)
        lib.refuse_partial(FENCE, mode)
    jobs = lib.jobs("OPENPETE_TIDY_JOBS")
    c, _ = ready_corpus(root, db_path, jobs, mode != "check")
    measure_corpus(c, root, jobs)
    return c


def clean_inputs(root, c):
    dirty = wr.dirty_set(root)
    dabs = {os.path.normpath(os.path.join(root, p)) for p in dirty}
    return dirty, {e.id for e in c.entries if dabs & set(e.deps)}


def mode_check(root, argv):
    c = corpus_for(root, "--ctest" in argv, "check")
    htext = lib.head_tsv(root, TSV)
    if htext is None:
        raise Refusal("HEAD carries no %s. Run `tidy_ratchet.py baseline`." % TSV)
    head, before_all = parse_tsv(htext)
    check_version(c, head)
    dirty, dirty_ids = clean_inputs(root, c)
    before = {k: v for k, v in before_all.items() if not c.config.out_of_config(k[0])}

    def decidable(k):
        return k[0] not in dirty and not (c.contrib.get(k, set()) & dirty_ids)
    verdict, _, bins = wr.decide(before, c.after, c.contrib, None, decidable,
                                 lambda k: False, {}, lambda k: False)
    n_dec = sum(1 for k in set(before) | set(c.after) if decidable(k))
    clean = sum(1 for e in c.entries if e.id in c.results and e.id not in dirty_ids)
    say("tidy-ratchet: check: %d of %d entries clean against HEAD"
        % (clean, len(c.entries)))
    engagement(c, len(c.after), n_dec)
    lib.print_bins({k: v for k, v in bins.items() if k != "RISE"},
                   quiet=("SHRINKABLE",))
    rc = 0
    fails, nol = failures(c), nolint_scan(root)
    if fails:
        say("tidy-ratchet: %d TU failure line(s):\n    %s" % (len(fails),
                                                            "\n    ".join(fails[:20])))
        rc = 1
    if nol:
        say("tidy-ratchet: NOLINT escapes:\n    " + "\n    ".join(nol))
        rc = 1
    if verdict == "REFUSED":
        say("tidy-ratchet: REFUSED  rises against HEAD's %s:" % TSV)
        print_rise(c, bins)
        say("A rise reached HEAD without the hook. Repair: fix it, or "
            "`tidy_ratchet.py tighten --accept <key> \"<reason>\"`.")
        rc = 1
    if not clean:
        raise Refusal("VACUOUS: no measured entry is clean against HEAD")
    if rc == 0:
        wr.prune_cache(c.cache_dir)
        say("tidy-ratchet: PASS")
    return rc


def mode_tighten(root, argv):
    accept = wr.parse_accept(argv)
    c = corpus_for(root, False, "tighten")
    htext = lib.head_tsv(root, TSV)
    if htext is None:
        raise Refusal("HEAD carries no %s. Run `baseline`." % TSV)
    head, before = parse_tsv(htext)
    check_version(c, head)
    dirty, dirty_ids = clean_inputs(root, c)

    def decidable(k):
        return k[0] not in dirty and not (c.contrib.get(k, set()) & dirty_ids)
    verdict, rows, bins = wr.decide(before, c.after, c.contrib, None, decidable,
                                    lambda k: True, accept, lambda k: True)
    engagement(c, len(c.after), len(rows))
    lib.print_bins({k: v for k, v in bins.items() if k != "RISE"})
    if rows == before:
        say("tidy-ratchet: %s is current (%d rows); nothing written." % (TSV, len(rows)))
    else:
        with open(os.path.join(root, TSV), "w") as fh:
            fh.write(render_tsv(c, rows, "tighten", head_sha(root)))
        say("tidy-ratchet: wrote %s (%d rows). Stage and commit it." % (TSV, len(rows)))
    if verdict == "REFUSED":
        print_rise(c, bins)
        return 1
    return 0


def mode_baseline(root, argv):
    c = corpus_for(root, False, "baseline")
    dirty, _ = clean_inputs(root, c)
    bad = sorted(p for p in dirty if in_scope(p))
    if bad:
        raise Refusal("baseline refuses dirty in-scope files: %s" % ", ".join(bad[:10]))
    fails = failures(c)
    if fails:
        raise Refusal("TU failures:\n    " + "\n    ".join(fails[:20]))
    rows = {k: (v, "") for k, v in c.after.items()}
    os.makedirs(os.path.join(root, os.path.dirname(TSV)), exist_ok=True)
    with open(os.path.join(root, TSV), "w") as fh:
        fh.write(render_tsv(c, rows, "baseline", head_sha(root)))
    engagement(c, len(rows), len(rows))
    per = {}
    for k, v in rows.items():
        per[k[1]] = per.get(k[1], 0) + v[0]
    say("tidy-ratchet: baseline: %d rows, %d locations -> %s" % (
        len(rows), sum(v[0] for v in rows.values()), TSV))
    for check, n in sorted(per.items(), key=lambda kv: -kv[1]):
        say("    %-60s %d" % (check, n))
    return 0


def mode_armed(root):
    if os.environ.get("OPENPETE_NO_COMMITS") == "1":
        say("tidy-ratchet: OPENPETE_NO_COMMITS=1; hook arming not required.")
        return 0
    why = lib.armed_reason(root, (wr.SCRIPT,))
    arm = lib.ARM
    if not why:
        p = git(root, "config", "--get", "merge.%s.driver" % tsv_merge.DRIVER_NAME,
                check=False)
        if p.stdout.strip() != tsv_merge.DRIVER_CONFIG:
            why = "merge.%s.driver is not configured" % tsv_merge.DRIVER_NAME
            arm = tsv_merge.ARM_MERGE
    if why:
        say("tidy-ratchet: DISARMED: %s.\n  Arm this clone once:  %s" % (why, arm))
        return 1
    say("tidy-ratchet: ARMED (%s)" % lib.HOOK_REL)
    return 0


def dispatch(root, mode, argv):
    if mode == "hook":
        return mode_hook(root)
    if mode == "check" and "--armed" in argv:
        return mode_armed(root)
    if mode == "check":
        return mode_check(root, argv[1:])
    if mode == "tighten":
        return mode_tighten(root, argv[1:])
    if mode == "baseline":
        return mode_baseline(root, argv[1:])
    return None


if __name__ == "__main__":
    sys.exit(lib.run(FENCE, dispatch, __doc__))
