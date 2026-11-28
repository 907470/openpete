#!/usr/bin/env python3
"""Verdict of one check_moby_flick.sh row (see that script for the instrument
and the pass criterion).

Usage: moby_flick_check.py <log> <game> <row> <lo> <hi> <keys>
Exit 0 PASS, 1 FAIL or VACUOUS.
"""
import re
import sys

SCREEN = re.compile(r'\[moby-screen vbl=\d+\] leg=inter \S+ m=([0-9a-f]+) cls=([0-9a-f]+)')
WROTE = re.compile(r'wrote intermediate .*target=(\d+)')
FLICK_MAX_RUN = 3   # captures; a longer absence is a leave and re-entry, not a flick


def parse_keys(keys):
    out = {}
    for tok in keys.split():
        if '=' in tok:
            k, v = tok.split('=', 1)
            out[k] = v
    return out


def main():
    log, game, row, lo, hi, keys = sys.argv[1:7]
    lo, hi = int(lo), int(hi)
    kv = parse_keys(keys)
    drawn_floor = int(kv.get('drawn', '1'))
    flick_max = int(kv.get('flick', '0'))

    caps = []          # (target key, {moby: class})
    cur = {}
    with open(log, errors='replace') as fh:
        for ln in fh:
            m = SCREEN.search(ln)
            if m:
                cur[m[1]] = m[2]
                continue
            m = WROTE.search(ln)
            if m:
                caps.append((int(m[1]), cur))
                cur = {}
    want = list(range(lo, hi + 1, 2))
    got = [k for k, _ in caps]
    if got != want:
        print(f'[moby-flick] game={game} row={row} FAIL (captures {len(got)} of {len(want)}; '
              f'first missing {next((k for k in want if k not in got), None)})')
        return 1

    mobys = sorted({mb for _, c in caps for mb in c})
    drawn = sum(len(c) for _, c in caps)
    flicks = []
    for mb in mobys:
        idx = [i for i, (_, c) in enumerate(caps) if mb in c]
        for a, b in zip(idx, idx[1:]):
            if 1 < b - a <= FLICK_MAX_RUN + 1:
                cls = caps[a][1][mb]
                flicks.append((caps[a + 1][0], mb, cls, b - a - 1))
    for key, mb, cls, run in flicks:
        print(f'  flick key={key} m={mb} cls={cls} absent={run}')
    if drawn < drawn_floor:
        verdict = 'VACUOUS'
    else:
        verdict = 'PASS' if len(flicks) <= flick_max else 'FAIL'
    print(f'[moby-flick] game={game} row={row} captures={len(caps)} mobys={len(mobys)} drawn={drawn} '
          f'flicks={len(flicks)} max={flick_max} verdict={verdict}')
    return 0 if verdict == 'PASS' else 1


if __name__ == '__main__':
    sys.exit(main())
