#!/usr/bin/env python3
"""Prelink one game's host and module objects for the iOS all-games app.

`ld -r` joins the objects into one; every global name the module objects
define and the host objects do not is made local, so the recompiled names
(func_*, the module descriptor, overlay dispatch) of the games in one app do
not collide. The host's names stay global: the shared code reaches the game
through them (<tag>_game_build). cmake/openpete_game.cmake, OPENPETE_IOS_ALL_GAMES.

Usage: ios_prelink_game.py --out X.o --host A.o B.o ... --module C.o D.o ...
"""
import argparse
import glob
import os
import subprocess
import sys
import tempfile


def resolve(path):
    """The object at PATH, allowing for build-setting text Xcode leaves
    unexpanded in a custom target's script (no architecture there)."""
    if os.path.exists(path):
        return path
    for arch_text in ("undefined_arch", "$(CURRENT_ARCH)", "${CURRENT_ARCH}"):
        if arch_text in path:
            fixed = path.replace(arch_text, "arm64")
            if os.path.exists(fixed):
                return fixed
    for text in ("$(EFFECTIVE_PLATFORM_NAME)", "${EFFECTIVE_PLATFORM_NAME}"):
        path = path.replace(text, "-iphoneos")
    path = path.replace("undefined_arch", "arm64").replace("$(CURRENT_ARCH)", "arm64")
    if os.path.exists(path):
        return path
    # Xcode puts a device build's objects in <target>.build/<Config>-iphoneos/, but the path a
    # custom command is given can name <target>.build/<Config>/ with no platform suffix.
    parts = path.split(os.sep)
    if "Objects-normal" in parts:
        at = parts.index("Objects-normal") - 1
        if at > 0 and not parts[at].endswith("-iphoneos"):
            fixed = os.sep.join(parts[:at] + [parts[at] + "-iphoneos"] + parts[at + 1:])
            if os.path.exists(fixed):
                return fixed
        # Any configuration folder of this target that holds the object.
        hits = glob.glob(os.sep.join(parts[:at] + ["*"] + parts[at + 1:]))
        if len(hits) == 1:
            return hits[0]
    hits = glob.glob(path.replace("$(CONFIGURATION)", "*"))
    if len(hits) == 1:
        return hits[0]
    sys.exit(f"ios_prelink_game: no object at {path}")


def global_defs(objects, private=False):
    """The global names the objects define; private external ones too with PRIVATE."""
    names = set()
    for chunk in range(0, len(objects), 200):
        out = subprocess.run(["xcrun", "nm", "-g", "-U", "-m", *objects[chunk:chunk + 200]],
                             check=True, capture_output=True, text=True).stdout
        for line in out.splitlines():
            if " external " not in line or ("private external" in line and not private):
                continue
            names.add(line.split()[-1])
    return names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--host", nargs="+", required=True)
    ap.add_argument("--module", nargs="+", required=True)
    args = ap.parse_args()
    host = [resolve(p) for p in args.host]
    module = [resolve(p) for p in args.module]
    keep = global_defs(host)
    hidden = global_defs(module) - keep
    with tempfile.NamedTemporaryFile("w", suffix=".exp", delete=False) as exp:
        exp.write("\n".join(sorted(keep)) + "\n")
    try:
        subprocess.run(["xcrun", "ld", "-r", "-arch", "arm64",
                        "-exported_symbols_list", exp.name,
                        "-o", args.out, *host, *module], check=True)
    finally:
        os.unlink(exp.name)
    left = global_defs([args.out])
    clash = global_defs([args.out], private=True) & hidden
    if clash:
        sys.exit(f"ios_prelink_game: {len(clash)} module names stayed global, e.g. {sorted(clash)[:5]}")
    print(f"ios_prelink_game: {os.path.basename(args.out)}: {len(host)} host + {len(module)} module "
          f"objects, {len(left)} global names kept, {len(hidden)} module names made local")


if __name__ == "__main__":
    main()
