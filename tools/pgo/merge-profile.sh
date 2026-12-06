#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later

# Merges the .profraw files of a training run into the indexed profile a release job reads, and
# checks that its file-local functions are keyed by source-root paths, as the release jobs name
# them (docs/CI.md, "Training a PGO profile").
#
#   tools/pgo/merge-profile.sh <llvm-profdata> <output.profdata> <.profraw file or directory>...
#
# Use the llvm-profdata of the LLVM that built the instrumented binary: Linux takes
# llvm-profdata-$PGO_LLVM_VERSION, Windows the one tools/windows/install-llvm.ps1 installs.

set -euo pipefail

if (( $# < 3 )); then
    echo "usage: $0 <llvm-profdata> <output.profdata> <.profraw file or directory>..." >&2
    exit 2
fi
profdata=$1
out=$2
shift 2

inputs=()
for arg in "$@"; do
    if [ -d "$arg" ]; then
        for file in "$arg"/*.profraw; do
            if [ -f "$file" ]; then inputs+=("$file"); fi
        done
    else
        inputs+=("$arg")
    fi
done
if (( ${#inputs[@]} == 0 )); then
    echo "No .profraw files in $*: counters are written only when the program exits normally" >&2
    exit 1
fi

# Merged beside the output and moved over it only once checked, so a failure keeps the old profile.
tmp=$(mktemp "$out.XXXXXX")
trap 'rm -f "$tmp"' EXIT
"$profdata" merge --instr -o "$tmp" "${inputs[@]}"
"$profdata" show --instr "$tmp" | grep -E '^(Total functions|Maximum function count|Total count):'

# A file-local function is named "<path>;<symbol>". An absolute path means the instrumented build
# lacked the release job's strip and prefix map, and those functions would never match.
absolute=$("$profdata" show --instr --all-functions "$tmp" |
    grep -E '^  [^ ].*;' | grep -cE '^  (/|[A-Za-z]:)' || true)
if (( absolute > 0 )); then
    echo "$absolute file-local functions are keyed by an absolute path: build the instrumented binary with release-binaries' pgo_train" >&2
    exit 1
fi
mv -f "$tmp" "$out"
echo "Wrote $out from ${#inputs[@]} .profraw files"
