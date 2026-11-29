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
`ExternalRevisions/SPIRV-Cross_repo_revision` moved to `95fe5ad403` and the deployment target at
12.0, which Xcode 27 requires. Nothing else is patched, so the dylib differs from the tag's own build
in the SPIRV-Cross revision it contains and nothing else.

Move on once a MoltenVK release pins SPIRV-Cross at or after that commit: point `cpmfile.json` back at
that release. Leave this pre-release asset in place, because a pinned archive is what an older commit
or branch downloads, and deleting it breaks those builds.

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

It prints the tar's SHA512, which is what `cpmfile.json` pins. The same steps run in GitHub Actions
(`.github/workflows/moltenvk-dylib.yml`): a push to a `capy/moltenvk-*` branch builds and checks the
dylib, a manual run with `publish` creates or uploads the release asset, and a push whose commit
message carries `[tester build]` also packages a macOS app from the pin.

## Pinning it

```json
"moltenvk": {
    "artifact": "MoltenVK-macOS-95fe5ad4.tar",
    "bundled": true,
    "hash": "<SHA512 of the tar>",
    "repo": "zortos293/Lichii",
    "version": "moltenvk-1.4.1-ryujinx-spirvcross-95fe5ad4"
}
```

`CMakeModules/CPMUtil.cmake` downloads `<repo>/releases/download/<version>/<artifact>` and refuses a
file whose SHA512 differs, and `externals/CMakeLists.txt` reads
`MoltenVK/dylib/macOS/libMoltenVK.dylib` out of it.

The asset name carries the SPIRV-Cross revision (`MoltenVK-macOS-<revision>.tar`), and a build never
replaces an asset that is already published: a pin is those exact bytes, and every branch and commit
that names them keeps downloading them. A different revision, or a changed build recipe, gets a
different name, and the workflow refuses to publish over an existing one. A change to the recipe
itself, such as a new CMake flag, keeps the revision and therefore the name: replace that asset
deliberately (delete it, republish, update the pin) rather than letting a build overwrite it.


