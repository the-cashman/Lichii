#!/bin/sh -e
set -eu
# SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds the bundled MoltenVK dylib with a chosen SPIRV-Cross revision and packs it as the
# MoltenVK-macOS.tar that cpmfile.json downloads. README.md here says why we build our own copy
# and how the result is pinned.
#
# Usage: build-dylib.sh <spirv-cross-commit> <work-dir> <output-tar>
# Requires: full Xcode (fetchDependencies runs xcodebuild), cmake, ninja, git

spirv_cross="${1:?usage: build-dylib.sh <spirv-cross-commit> <work-dir> <output-tar>}"
work="${2:?usage: build-dylib.sh <spirv-cross-commit> <work-dir> <output-tar>}"
output="${3:?usage: build-dylib.sh <spirv-cross-commit> <work-dir> <output-tar>}"

moltenvk_repo="${MOLTENVK_REPO:-V380-Ori/Ryujinx.MoltenVK}"
moltenvk_tag="${MOLTENVK_TAG:-v1.4.1-ryujinx}"
# MoltenVK 1.4.1 targets macOS 11, which Xcode 27 no longer accepts; Lichii ships for macOS 15.
deployment_target="${MACOSX_DEPLOYMENT_TARGET:-12.0}"
export MACOSX_DEPLOYMENT_TARGET="$deployment_target"
parallel="${PARALLEL:-3}"

mkdir -p "$work" "$(dirname "$output")"
# Absolute, because fetchDependencies runs from "$work/src" and reads the xcconfig below by this path.
work=$(CDPATH='' cd -- "$work" && pwd)
# fetchDependencies builds its projects with xcodebuild, and a project's own setting (11.0 in
# ExternalDependencies.xcodeproj) wins over the environment: Xcode 27 then stops on it. An xcconfig
# named by XCODE_XCCONFIG_FILE overrides every project setting. It replaces any XCODE_XCCONFIG_FILE the
# caller set.
printf 'MACOSX_DEPLOYMENT_TARGET = %s\n' "$deployment_target" > "$work/deployment-target.xcconfig"
export XCODE_XCCONFIG_FILE="$work/deployment-target.xcconfig"
if [ -d "$work/src/.git" ]; then
    # The checkout is reused, so it has to be the one this run asked for.
    origin=$(git -C "$work/src" remote get-url origin)
    tag=$(git -C "$work/src" describe --tags --exact-match 2>/dev/null || true)
    if [ "$origin" != "https://github.com/$moltenvk_repo.git" ] || [ "$tag" != "$moltenvk_tag" ]; then
        echo "error: $work/src is $origin at $tag, not $moltenvk_repo at $moltenvk_tag" >&2
        echo "       use another work directory" >&2
        exit 1
    fi
    # Back to the tag's tracked files, so the edits below, the patches included, apply to them
    # again. Untracked files stay (fetchDependencies' External/ is reused on purpose), so on reuse
    # `git apply` below fails for a patch that adds a file: use a fresh work directory for that.
    git -C "$work/src" checkout -q -- .
else
    git clone --depth 1 --branch "$moltenvk_tag" "https://github.com/$moltenvk_repo.git" "$work/src"
fi
echo "$spirv_cross" > "$work/src/ExternalRevisions/SPIRV-Cross_repo_revision"

# The tag keeps two files upstream v1.4.1 deleted (MVKDescriptor.h and MVKDescriptor.mm, whose
# structs moved to MVKDescriptorSet.h): the fork's own release builds with the Xcode project, which
# does not list them, but CMake globs every source and then the structs are defined twice. Removing
# them makes this the same source set the fork's release was built from.
rm -f "$work/src/MoltenVK/MoltenVK/GPUObjects/MVKDescriptor.h" \
      "$work/src/MoltenVK/MoltenVK/GPUObjects/MVKDescriptor.mm"

# Fixes to the tag that its own release lacks, in name order (README.md says what each does).
patches=$(CDPATH='' cd -- "$(dirname -- "$0")/patches" && pwd)
for patch in "$patches"/*.patch; do
    echo "applying $(basename "$patch")"
    git -C "$work/src" apply "$patch"
done

(
    cd "$work/src"
    ./fetchDependencies --macos
)

# Universal, as the artefact this replaces is: an Intel Mac building Lichii itself has to be able
# to link it.
# The private API is what the artefact this replaces has: its Xcode project does not define
# MVK_USE_METAL_PRIVATE_API, so the header's 1 applies, while this CMake option defaults to OFF and
# would report logic operations and wide lines as unsupported.
cmake -S "$work/src" -B "$work/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$deployment_target" \
    -DMVK_USE_METAL_PRIVATE_API=ON
cmake --build "$work/build" --target MoltenVK --parallel "$parallel"

# The build makes libMoltenVK.<version>.dylib and symlinks; the artefact the pin replaces holds one
# file called libMoltenVK.dylib, so the real file is copied under that name.
dylib=$(find "$work/build" -type f -name 'libMoltenVK.*.dylib' | head -1)
if [ -z "$dylib" ]; then
    dylib=$(find "$work/build" -type f -name 'libMoltenVK.dylib' | head -1)
fi
if [ -z "$dylib" ]; then
    echo "error: libMoltenVK.dylib was not built" >&2
    exit 1
fi
echo "dylib: $dylib"
lipo -info "$dylib"

# CPM extracts the tar and takes its single top-level directory as the package root, so the tar
# carries MoltenVK/MoltenVK/dylib/macOS/libMoltenVK.dylib, as the artefact this replaces does. The
# consumer then reads MoltenVK/dylib/macOS/libMoltenVK.dylib out of the package root
# (externals/CMakeLists.txt).
stage="$work/stage"
rm -rf "$stage"
mkdir -p "$stage/MoltenVK/MoltenVK/dylib/macOS"
cp "$dylib" "$stage/MoltenVK/MoltenVK/dylib/macOS/libMoltenVK.dylib"
# CMake gives the library the install name of its versioned file; the artefact this replaces is one
# file called libMoltenVK.dylib that carries @rpath/libMoltenVK.dylib, so ours carries it too.
install_name_tool -id @rpath/libMoltenVK.dylib "$stage/MoltenVK/MoltenVK/dylib/macOS/libMoltenVK.dylib"
otool -D "$stage/MoltenVK/MoltenVK/dylib/macOS/libMoltenVK.dylib"
# Lichii's app bundle is signed after linking, and codesign refuses a bundle that holds an unsigned
# dylib. The artefact this replaces is ad-hoc signed too.
codesign --force --sign - "$stage/MoltenVK/MoltenVK/dylib/macOS/libMoltenVK.dylib"
codesign --verify --strict "$stage/MoltenVK/MoltenVK/dylib/macOS/libMoltenVK.dylib"
tar -cf "$output" -C "$stage" MoltenVK
find "$stage" -name 'libMoltenVK.dylib'
echo "packed: $output"
shasum -a 512 "$output"
