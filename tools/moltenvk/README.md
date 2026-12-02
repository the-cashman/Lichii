# The bundled MoltenVK dylib

`cpmfile.json` pins the MoltenVK dylib that Lichii links on macOS
(`LICHII_USE_BUNDLED_MOLTENVK`, on by default). That dylib contains SPIRV-Cross, the SPIR-V to MSL
translator, so a SPIRV-Cross change reaches us only through a MoltenVK build that pins it.

## Why we build the dylib ourselves

The pinned MoltenVK is `V380-Ori/Ryujinx.MoltenVK` `v1.4.1-ryujinx`, which pins SPIRV-Cross
`adec7acb` (November 2025). SPIRV-Cross emits the helpers it uses for precise (`NoContraction`)
arithmetic as `[[clang::optnone]]` functions for MSL below 3.2, which MoltenVK uses on macOS, so the
Metal compiler never inlines them: every precise add, subtract and multiply in a shader is a real
function call. KhronosGroup/SPIRV-Cross#2762 (`95fe5ad403`, 27 November 2026) emits those helpers
inlinable with the contraction turned off inside, and #2693 measured Ocarina of Time on an M6 at
13.8 to 22.8 fps standing (GPU time per frame 71.8 to 43.0 ms) from that one commit alone.

No MoltenVK release pins it yet: the fork's last release is that same November 2025 tag, and
KhronosGroup/MoltenVK 1.4.2 pins SPIRV-Cross `6c09849f` (July 2026). So the pin points at a release
asset this repository builds: the pinned MoltenVK tag, rebuilt with only
`ExternalRevisions/SPIRV-Cross_repo_revision` moved to `95fe5ad403`, the deployment target at
12.0, which Xcode 27 requires, and the patches under `patches/` (below): two pipeline cache fixes
and `VK_KHR_cooperative_matrix`. Nothing else is patched.

Move on once a MoltenVK release pins SPIRV-Cross at or after that commit: point `cpmfile.json` back at
that release. Leave this pre-release asset in place, because a pinned archive is what an older commit
or branch downloads, and deleting it breaks those builds.

## Patches

`build-dylib.sh` applies every `patches/*.patch` to the tag, in name order, with `git apply`. The
first two fix how MoltenVK's pipeline cache handles a shader whose MSL Metal does not compile:

- `0001` leaves such a shader library out of `vkGetPipelineCacheData()`. The tag serializes it with
  the others.
- `0002` drops such a library when pipeline cache data is read, with a warning, instead of failing
  the whole `vkCreatePipelineCache()`. The tag compiles every library in the data while it creates
  the cache, and one compile error fails all of it with `VK_ERROR_INITIALIZATION_FAILED`. A library
  dropped this way is no longer in the cache, so the next save leaves it out.
  The library is gone from memory too. If a pipeline needs that shader later in the session,
  MoltenVK converts and compiles it again, and the compile fails once more, on top of the one failed
  try while loading. That is at most once per session, not per frame, and it is intended: 0002 keeps
  nothing that did not compile.

Without them, one shader Metal rejects poisons the driver pipeline cache file: every later load of
the file fails, Lichii deletes it (`Driver rejected the Vulkan pipeline cache file`), and the
pipelines it held are built again. Ocarina of Time does this on an Apple M6 when the shader precache
is on: two compute programs it builds exceed Metal's bracket nesting limit of 256.

`0003` to `0007` expose `VK_KHR_cooperative_matrix`, which Lichii uses for the guest's HMMA (its
tensor operations) on Apple GPUs:

- `0003` and `0004` are an earlier revision of KhronosGroup/MoltenVK#2753 (Zain Sharief, open
  upstream; its head has since added specialization-constant dimensions): the extension, its
  feature on Apple7 and later GPUs, and three 8x8x8 subgroup shapes (f16, f32, and f16 inputs with
  an f32 accumulator). The SPIRV-Cross revision above already converts those matrices to MSL
  `simdgroup_matrix` (KhronosGroup/SPIRV-Cross#2596, #2645, #2736), so SPIRV-Cross is not patched.
- `0005` turns the feature off where Metal has no MSL 3.1, which SPIRV-Cross needs for them, and
  takes the extension away wherever the feature is off.
- `0006` converts a module that declares `CooperativeMatrixKHR` at MSL 3.1, and compiles its library
  with that language version, while every other module keeps the device's MSL version (this fork
  defaults to 2.4).

- `0007` reports `cooperativeMatrixRobustBufferAccess` as unsupported and checks both members of the
  feature struct at `vkCreateDevice()`, so asking for it fails with `VK_ERROR_FEATURE_NOT_PRESENT`.
  The port left the member as the application passed it and checked only the first one.

`0003` to `0006` are taken unchanged from danieljesus/Ryujinx.MoltenVK `lichii-coopmat`, where they
have shipped in the `v1.4.1-ryujinx-coopmat` dylibs since 2026-11-21; `0007` is a fix of ours on top.
Drop `0003`, `0004` and `0007` once a MoltenVK release with #2753 (and an equivalent of `0007`) is
pinned.

`0006` changes MoltenVK's serialized pipeline cache. A dylib without it aborts while reading a cache
the patched one wrote, instead of rejecting it. Lichii keeps no Vulkan driver pipeline cache on
MoltenVK (#2785: `Device::DriverCachesPipelines()`), so no such file is written or read and a pin with
or without these patches needs no `VideoCommon::VulkanPipelineCacheVersion` bump. If that changes,
the commit that pins a dylib with or without them has to move the cache to a new file version
without carrying the old one over.

KhronosGroup/MoltenVK#2901 (open) compiles cached libraries when they are first used instead, which
also stops one bad library from failing the load. When the pinned MoltenVK has that:

- drop `0002`;
- change `0001` before keeping it. Under #2901, a library read from cache data and not used in that
  session has no `MTLLibrary` either, so `0001`'s test would leave good libraries out of the saved
  data. It has to test for a compile that failed.

## Build it against an SDK with Metal 4

The device feature set comes from the SDK the dylib is compiled against, not from the chip it runs on:
MoltenVK gates `supportsMetal4` and `supportsApple10` behind `MVK_XCODE_26` (SDK 260000), and what
that gate feeds is real — the 32 KiB maximum texture dimension, sampler mip LOD bias and depth bounds
test all report as unsupported without it, which a Maxwell3D translator loses. So the workflow builds
the dylib on `macos-26` (Xcode 26, macOS 26 SDK) while the tester app stays on `macos-15` for release
parity, and the run fails when the built dylib's load commands name an SDK older than 26. Build locally
with Xcode 26 or newer, not with an older one.

Logic operations, wide lines and provoking-vertex-last are a separate mechanism, unrelated to the SDK:
MoltenVK takes those from `useMetalPrivateAPI` at runtime, which this recipe turns on with
`-DMVK_USE_METAL_PRIVATE_API=ON`.

## Rebuilding it

`build-dylib.sh` does it on any Apple silicon Mac with full Xcode 26 or newer, cmake and ninja
(MoltenVK's `fetchDependencies` runs `xcodebuild`):

```sh
tools/moltenvk/build-dylib.sh 95fe5ad4032bb91d97c46255a2a190985d0619ed /tmp/moltenvk /tmp/MoltenVK-macOS.tar
```

It prints the SHA512 of the tar it made. A pin records the SHA512 of the tar that was published.

The build is not bit-reproducible: two builds of the same recipe have given different bytes. Treat a
rebuild as a new dylib with a new hash. It does not regenerate a pinned asset, and it cannot be
published under an existing name.

The same steps run in GitHub Actions
(`.github/workflows/moltenvk-dylib.yml`): a push to a `capy/moltenvk-*` branch builds and checks the
dylib, a manual run with `publish` creates or uploads the release asset, and a push whose commit
message carries `[tester build]` also packages a macOS app from the pin and publishes it on the
`lichii-tester` release.

## Pinning it

A pin is a release tag (`version`), an asset in it (`artifact`) and the asset's SHA512 (`hash`):

```json
"moltenvk": {
    "artifact": "MoltenVK-macOS-95fe5ad4-r<recipe>.tar",
    "bundled": true,
    "hash": "<SHA512 of the tar>",
    "repo": "zortos293/Lichii",
    "version": "moltenvk-1.4.1-ryujinx-spirvcross-95fe5ad4-r<recipe>"
}
```

`<recipe>` is what `tools/moltenvk/recipe-id.sh` prints: 8 hex digits of Git's object ids for
`build-dylib.sh` and `patches/` at the commit. It refuses when either differs from the commit, since
the script builds from the files on disk.

It covers those two files and nothing else. A patch, or a CMake flag or default inside
`build-dylib.sh`, changes it. These do not:

- the workflow's own settings, such as `MACOSX_DEPLOYMENT_TARGET` or `MOLTENVK_REPO`
  (`MOLTENVK_TAG` is part of the tag, that is, of `version`);
- the runner image and its SDK;
- a local caller's environment.

So a recipe change made on the workflow side also needs a change to `build-dylib.sh`. Any edit to
`build-dylib.sh`, comments included, changes the id. It therefore needs a publish and a re-pin, with
the one-time cache discard described below.

`CMakeModules/CPMUtil.cmake` downloads `<repo>/releases/download/<version>/<artifact>` and refuses a
file whose SHA512 differs, and `externals/CMakeLists.txt` reads
`MoltenVK/dylib/macOS/libMoltenVK.dylib` out of it. The hash is checked only when it downloads,
though: the package's cache directory (`.cache/cpm/moltenvk/<version>`) is keyed on `version` alone,
and a cached copy is used as it is. CI restores `.cache/cpm` from earlier runs, so a pin that changes
`artifact` and `hash` but keeps `version` still builds with the old dylib wherever a cache is
restored.

So any change to the dylib's bytes gets a new `version`, which means a new release tag with its asset.
An asset that is already published is never replaced or deleted, because older commits and branches
pin those bytes and keep downloading them. This holds for a new SPIRV-Cross revision and for a change
to the recipe itself, such as a CMake flag or a patch: the tag and the asset name carry both the
SPIRV-Cross revision and the recipe id.

`.github/workflows/moltenvk-dylib.yml` names the tag and the asset this way: it runs
`recipe-id.sh` once, its publish step uses the result, and the tester app checks the pin against it;
the app itself goes to the `lichii-tester` release. A recipe change goes out in this order:

1. A manual run with `publish` creates the new tag and its asset.
2. A commit re-pins `cpmfile.json` to them.
3. Then tester builds. Before the re-pin, a tester build stops at "Check the pin names this run's
   release". That is on purpose: it would otherwise package the old dylib as if it were the new one.

## A new dylib discards each user's driver pipeline cache once

This applies only to builds that keep a Vulkan driver pipeline cache on MoltenVK, which nx2 has not
done since #2785.

MoltenVK writes up to 8 characters of a Git short hash, read as hex, into `pipelineCacheUUID`. Outside
a Git repository the hash is empty, and it uses its version number instead. It reads cache data
whose UUID differs as an empty cache, without an error.

Its `CMakeLists.txt` runs `git rev-parse --short HEAD` in CMake's working directory, which is wherever
`build-dylib.sh` was started. From a Lichii checkout, as in the workflow, that is the Lichii commit:
7 characters in the workflow's shallow checkout, and possibly more in a full clone, which gives
another UUID for the same commit. So every build from a different commit gets a new UUID. On the
first boot with it:

- `vkCreatePipelineCache` succeeds with an empty cache, and Lichii counts the cache as restored
  (`Loaded Vulkan driver pipeline cache`).
- With the shader precache off (the default), the pipelines are built again as Lichii's own shader
  cache and the game ask for them, and the driver cache is saved with them from then on.
- With the shader precache on, its "done" marker does not include MoltenVK's UUID. So if the marker
  still matches, that is, nothing else it records has changed, the precache reports
  `compute programs already done for this driver` and does not build its programs into the empty
  cache. Each one then compiles when the game first uses it, for as long as the marker stays.
