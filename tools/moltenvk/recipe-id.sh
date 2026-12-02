#!/bin/sh
set -eu
# SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Prints the recipe id: 8 hex digits that change whenever build-dylib.sh or patches/ change at HEAD,
# and only then. The release tag and the asset name of a published dylib carry it next to the
# SPIRV-Cross revision (README.md, "Pinning it").
#
# It hashes Git's own record of the two at HEAD (`git ls-tree`: modes, object ids and names), not the
# files on disk, so it is the same in any checkout of a commit whatever the locale, line endings or
# glob order, and it is defined with no patches at all. build-dylib.sh builds from the files on disk,
# so this refuses when they differ from HEAD: the id would not describe the build.

CDPATH='' cd -- "$(dirname -- "$0")"
if ! tree=$(git ls-tree HEAD build-dylib.sh patches) || [ -z "$tree" ]; then
    echo "recipe-id.sh: no build-dylib.sh at HEAD here" >&2
    exit 1
fi
if ! changes=$(git status --porcelain --untracked-files=all --ignored -- build-dylib.sh patches) ||
    [ -n "$changes" ]; then
    echo "recipe-id.sh: build-dylib.sh or patches/ differ from HEAD (untracked and ignored files"\
         "included); commit them first" >&2
    exit 1
fi
id=$(printf '%s\n' "$tree" | git hash-object --stdin)
printf '%.8s\n' "$id"
