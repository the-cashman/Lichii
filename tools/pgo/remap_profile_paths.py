#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later

r"""Rewrite the checkout paths in an LLVM instrumentation profile's file-local function names.

A profile names a file-local (static or anonymous-namespace) function "<source path>;<symbol>".
The release jobs strip those paths down to the source root (docs/CI.md), so a profile trained
without that mapping keys its local functions by the training checkout and they never match.
This rewrites each mapped path prefix and, for MSVC symbols, the ?A0x<hash>@ anonymous namespace
tag that clang-cl derives from the source path (xxh3 of it, truncated to 32 bits), then writes the
profile again with llvm-profdata. Use the llvm-profdata of the LLVM the job compiles with: an
older reader refuses a newer writer's format.

clang-cl 22 hashes the path as the build passed it, which -fmacro-prefix-map does not change
(LLVM 23 hashes the mapped path), so --anon-prefix gives the checkout the job builds in.

Example (Windows profile trained in C:\lx\src-PGO with its build in C:\lx\build-instr-PGO):

    python3 -I tools/pgo/remap_profile_paths.py --llvm-profdata llvm-profdata-22 \
        --map 'C:\lx\build-instr-PGO\=build\release\' --map 'C:\lx\src-PGO\=' \
        --anon-prefix 'D:\a\Lichii\Lichii\' lichii-windows.profdata lichii-windows.profdata
"""

import argparse
import os
import re
import subprocess
import sys
import tempfile

ANON = re.compile(r"\?A0x([0-9A-F]{1,8})@")
TOTALS = ("Total functions:", "Maximum function count:", "Total count:")


def anon_hash(path):
    try:
        import xxhash
    except ImportError:
        sys.exit("MSVC anonymous namespace names need the xxhash module (pip install xxhash)")
    return "%X" % (xxhash.xxh3_64_intdigest(path.encode()) & 0xFFFFFFFF)


def show(profdata, profile, all_functions):
    args = [profdata, "show", "--instr"] + (["--all-functions"] if all_functions else []) + [profile]
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


def function_names(listing):
    for line in listing.splitlines():
        if line.startswith("  ") and not line.startswith("   ") and line.endswith(":"):
            yield line[2:-1]


def totals(listing):
    return [line for line in listing.splitlines() if line.startswith(TOTALS)]


def remap(name, maps, anon_prefix, stats):
    path, sep, symbol = name.partition(";")
    if not sep:
        return None
    for old, new in maps:
        if path.startswith(old):
            break
    else:
        stats["unmapped"] += 1
        return None
    new_path = new + path[len(old):]
    tags = set(ANON.findall(symbol))
    if tags:
        if tags != {anon_hash(path)}:
            stats["foreign anonymous namespace tag"] += 1
            return None
        symbol = symbol.replace("?A0x%s@" % tags.pop(), "?A0x%s@" % anon_hash(anon_prefix + new_path))
        stats["anonymous namespace"] += 1
    stats["remapped"] += 1
    return new_path + ";" + symbol


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--llvm-profdata", required=True)
    parser.add_argument("--map", action="append", required=True, metavar="OLD=NEW",
                        help="path prefix to replace; the longest matching OLD wins")
    parser.add_argument("--anon-prefix", default="", metavar="ROOT",
                        help="prefix of the rewritten path that the compiler hashes into MSVC "
                             "anonymous namespace names (the checkout, for clang-cl 22)")
    parser.add_argument("input")
    parser.add_argument("output")
    args = parser.parse_args()

    maps = [tuple(m.split("=", 1)) for m in args.map]
    if any(len(m) != 2 or not m[0] for m in maps):
        sys.exit("--map takes OLD=NEW with a non-empty OLD")
    maps.sort(key=lambda m: -len(m[0]))

    before = show(args.llvm_profdata, args.input, False)
    names = list(function_names(show(args.llvm_profdata, args.input, True)))
    stats = {"remapped": 0, "anonymous namespace": 0, "unmapped": 0,
             "foreign anonymous namespace tag": 0, "name with a space": 0}
    table = {}
    for name in names:
        new_name = remap(name, maps, args.anon_prefix, stats)
        if new_name is None or new_name == name:
            continue
        if " " in name or " " in new_name:
            stats["name with a space"] += 1
            continue
        table[name] = new_name
    targets = set(table.values())
    clashes = targets & (set(names) - set(table))
    if len(targets) != len(table) or clashes:
        sys.exit("remapping would merge %d functions into others" % (len(table) - len(targets) + len(clashes)))

    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(args.output))) as tmp:
        mapping = os.path.join(tmp, "remap.txt")
        with open(mapping, "w", encoding="utf-8", newline="\n") as f:
            for old, new in table.items():
                f.write("%s %s\n" % (old, new))
        out = os.path.join(tmp, "out.profdata")
        subprocess.run([args.llvm_profdata, "merge", "--instr", "--remapping-file=" + mapping,
                        "-o", out, args.input], check=True)
        after = show(args.llvm_profdata, out, False)
        if totals(before) != totals(after):
            sys.exit("totals changed:\n%s\n---\n%s" % ("\n".join(totals(before)), "\n".join(totals(after))))
        os.replace(out, args.output)

    print("%d function names, %d with a file prefix" % (len(names), sum(";" in n for n in names)))
    for key, value in stats.items():
        print("%s: %d" % (key, value))
    print("\n".join(totals(after)))


if __name__ == "__main__":
    main()
