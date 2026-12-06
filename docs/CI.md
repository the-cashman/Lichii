# CI and release guide

## Lichii release builds

Run `release-binaries` on the desired branch. Set `publish_release`, `include_whats_new`, `nsight_aftermath`, and `pgo_train` to false for an unpublished test of the full release matrix. The PGO mismatch summary runs only for the Linux x86_64 and Windows x86_64 PGO jobs. It counts compiler warnings: functions that lost their profile data, how many of them had nonzero counts, and how many warn that a function has no profile data. The same counts appear in the job log as a `PGO profile <file>` notice, with a warning when they pass `PGO_MISMATCH_MAX` or `PGO_MISSING_MAX`. `pgo_train` builds instrumented binaries for training a profile instead (see [Training a PGO profile](#training-a-pgo-profile)).

Linux ARM64 PGO installations with the fallback updater (starting with build 116) select the standard ARM64 package on their next update to a release without PGO: AppImage for AppImage installations, `.tar.gz` for unpacked installations. A writable AppImage can be replaced in place; a tarball must be unpacked manually. Builds 75 and 83 match only PGO assets and can first update through an existing PGO release such as [build 386](https://github.com/zortos293/Lichii/releases/tag/build-386) while the updater still lists it. If no update appears, or if you use build 70, which shipped without an updater, download the standard ARM64 package from [GitHub Releases](https://github.com/zortos293/Lichii/releases).

## Eglantine pipeline design (not Lichii's active workflow)

This document describes the split GitHub Actions pipeline added with this change. It is not yet a live workflow until the files have been merged to the required branches and the repository settings below have been applied.

## What runs when

| Event                                                  | What it builds                                                        | Publishes?                                                                 |
| ------------------------------------------------------ | --------------------------------------------------------------------- | -------------------------------------------------------------------------- |
| Push to `nx2` that changes `VERSION` or `CHANGELOG.md` | Stable release or release candidate, based on the suffix in `VERSION` | Yes, unless the exact tag already exists or the changelog section is empty |
| Scheduled run at 03:00 UTC daily                       | Latest `nx2` commit                                                   | Yes; skipped when the latest daily already points at that commit           |
| Actions → `ci` → Run workflow, `kind: branch`          | The selected branch                                                   | Yes by default; can be disabled                                            |
| Actions → `ci` → Run workflow, `kind: daily`           | `nx2` only, even if another branch is selected the run is rejected    | Yes by default; can be disabled                                            |
| Same-repository PR with label `ci:build`               | PR head commit; rebuilt on synchronize/reopen                         | Yes, as a rolling branch pre-release                                       |
| Fork PR                                                | No build from the base repository                                     | No; see “Forks” below                                                      |

**Important behavior change:** the previous `release-binaries.yml` built on selected source/build-file pushes to `nx2` and `nx2-experimental`. This design instead runs the release pipeline on `VERSION` or `CHANGELOG.md` changes, scheduled daily, manual requests, or explicitly labelled same-repository PRs. Ordinary source pushes do not trigger this release pipeline. A changelog-only push retries a previously blocked version release; once its tag exists, the duplicate check skips it. The `nx2-experimental` branch is not included in the new release triggers.

The schedule is defined in UTC, and GitHub schedules are not guaranteed to start at the exact minute. On public repositories, GitHub can disable scheduled workflows after 60 days without repository activity; high Actions load can also delay runs. The scheduled workflow runs from the repository's default branch, then checks out `nx2` for the actual build. See the one-time setup section: the reusable workflow files must also exist on the default branch.

**First-merge warning:** adding `ci.yml` and `VERSION` together to `nx2` triggers the initial version workflow. The supplied `CHANGELOG.md` intentionally leaves `[0.1.0]` empty rather than inventing release notes, so the first run fails safely at preflight until maintainers add real notes. Add the notes before the cutover merge to publish immediately, or add them in a follow-up changelog-only commit; `CHANGELOG.md` is also a push trigger for this recovery case. Confirm `VERSION`, permissions, and whether the first run should publish before merging the cutover.

## Version and changelog rules

`VERSION` is the single source of truth. It must contain exactly one version on one line:

```text
X.Y.Z
X.Y.Z-rcN
```

Examples: `0.1.0-rc1`, `0.1.0`, `0.1.1-rc1`. Numeric components cannot have leading zeroes. The bundle starts with `0.1.0-rc1` as a **suggested starting point**, not as an existing Eglantine version convention. The current public releases use `build-<run number>`; confirm the first semantic version with maintainers before merging this value. The included `[0.1.0]` changelog section is intentionally empty and must receive the real initial release notes before the first versioned release can publish.

Add changes to the top `## [Unreleased]` section in `CHANGELOG.md`. When a new candidate is prepared, the bump script moves those entries beneath `## [X.Y.Z]` and leaves an empty `## [Unreleased]` section ready for the next cycle. The RC and stable release notes come from that version section; an absent or empty section fails before the build is published.

### Creating a release

1. For the initial `0.1.0-rc1`, add the real candidate notes under `## [0.1.0]`; after the first stable release, add new notes under `## [Unreleased]` and commit them to `nx2`.
2. Open Actions → `bump-version` → Run workflow. Choose one of:
   - `patch`: `0.1.0` → `0.1.1-rc1`.
   - `minor`: `0.1.0` → `0.2.0-rc1`.
   - `major`: `0.1.0` → `1.0.0-rc1`.
   - `rc`: `0.2.0-rc1` → `0.2.0-rc2`.
   - `release`: `0.2.0-rcN` → `0.2.0`.
3. The workflow commits the changed `VERSION` and `CHANGELOG.md` to `release/vX.Y.Z[-rcN]` and opens (or updates) a PR into `nx2`.
4. Review and merge the PR. The merge push changes `VERSION`, which starts `ci`.
5. Test the RC binaries before selecting `release` to promote that candidate to stable.

The bump workflow does not merge the PR for you. The merge is the approval gate. Merge or close the current release PR before starting another bump; otherwise the next run starts again from the still-unmerged `nx2` version. The helper script refuses to start a new major/minor/patch candidate while the current `VERSION` is still an RC; finish or promote that RC first. If branch protection requires CI on release PRs, add `ci:build` after reviewing the generated PR so it gets a CI run.

The CI duplicate check refuses to publish a tag that already exists. It does **not** compare the new semantic version numerically with the latest release, so maintainers must keep version numbers moving forward. If a failed run did not create the release/tag, re-run the workflow after fixing the failure.

## Running a build manually

Open Actions → `ci` → Run workflow. Select the branch to build and choose:

- **kind**: `branch` for a test build, or `daily` for a forced daily build of `nx2` only.
- **platforms**: `all`, `linux`, `windows`, or `macos`. A single-platform run produces a partial release with only that platform's assets.
- **pgo**: `none` or `both`. For manual runs, `none` is the default. `both` adds the Linux x86_64 and Windows x86_64 PGO variants. Linux ARM64 and macOS have no PGO variant.
- **publish**: enabled by default. Disable it to keep the build as workflow artifacts without creating/updating a GitHub release.

For automatic `nx2` version releases and scheduled daily builds, the workflow requests both PGO variants by default. Label-triggered PR builds default to non-PGO to keep test builds quicker.

A manual `daily` run is restricted to the `nx2` ref. It forces a fresh daily build for that date; with `publish: true`, it replaces the existing `daily-YYYYMMDD` release for the same day.

## Pull request and branch builds

For a same-repository PR, a maintainer should add the `ci:build` label only after reviewing the source as trusted. A build runs when the label is added, when the PR is synchronized with new commits, and when it is reopened (as long as the label remains). It checks out the PR head commit rather than GitHub's synthetic merge commit. The release job needs `contents: write` to create the rolling branch release, so the label is an explicit trust/approval boundary; do not use it as an automatic label for untrusted contribution code. The optional Discord webhook is not passed to PR-triggered release calls. The branch release is named `branch-<slug>-<short-hash>` and is deleted when the PR closes or its branch is deleted. A weekly sweep removes branch releases whose source branches no longer exist.

The hash suffix makes the generated branch tag collision-resistant even when two branch names normalize to the same text. Repeated builds of the same branch update the same rolling pre-release; older branch assets are replaced rather than accumulated.

### Forks

The base repository does not build or publish fork PR code. This is intentional: the workflow would otherwise execute untrusted code in a repository context with access to repository-level publishing permissions. A contributor who needs a build can enable Actions in their fork and run `ci` manually there; the release, if published, belongs to that fork.

Both the scheme-preparation job and the publishing job check out CI helper scripts from the repository's default branch, not from the branch/PR commit being packaged. The preparation job fetches the target commit as Git data and reads `VERSION` from it only for a version-triggered push. The publishing job fetches the target commit for Git history and, for stable/RC notes, reads that commit's `CHANGELOG.md`. Do not change this separation: the release job has `contents: write` and must not execute scripts supplied by PR/branch build commits.

## Build outputs

| Platform            | Default output               | Optional PGO output    |
| ------------------- | ---------------------------- | ---------------------- |
| Linux x86_64        | AppImage and `.tar.gz`       | AppImage and `.tar.gz` |
| Linux aarch64       | AppImage and `.tar.gz`       | Not built              |
| Windows x86_64      | clang-cl + ThinLTO `.zip`    | clang-cl + ThinLTO + PGO `.zip` |
| macOS Apple Silicon | App bundle `.zip` and `.dmg` | Not built              |

The existing build steps use the repository's current CMake targets (`lichii` and `lichii-cmd`) and package the produced `eglantine` and `eden-cli` binaries. Linux AppImages require glibc 2.39 or newer. Linux tarballs hold the same files as the AppImage, unpacked, with `lichii` and `eden-cli` links at the top. The standard Windows build uses clang-cl from a pinned LLVM release (`tools/windows/install-llvm.ps1`, shared with the Windows build-check job) in Release mode with ThinLTO, against the MSVC headers, runtime and SDK. MSVC itself still builds the project for development but is not used for releases. Windows archives contain the deployed runtime dependencies. macOS artifacts are ad-hoc signed, not notarized; Gatekeeper may require the user to approve the app on first launch.

Build artifacts are retained for seven days. Published GitHub Release assets remain available until a release is deleted. Daily releases are pruned to approximately the seven most recent; branch releases are rolling and are cleaned up when no longer needed.

## Build caches

`build-check.yml` and `release-binaries.yml` cache compiler objects (ccache on every platform, plus lld's ThinLTO cache for the Windows release builds), CPM downloads, the x86-64 release jobs' apt packages and fsr4-vk. A run can restore caches saved on its own ref and on `nx2`, the default branch, and the repository holds 10 GB of caches before GitHub evicts the least recently used.

So only `nx2` saves compiler, CPM and apt caches. Pull requests and branch release builds restore `nx2`'s entries and save none: their own entries helped only that ref, and with one per pull request push they filled the 10 GB and evicted the release caches, whose builds then compiled from scratch. After each save, `tools/ci/prune-caches.sh` deletes the older `nx2` entries of the same family, and each build evicts the ccache entries it didn't use, so a family's entry stays one build's size. A run on `nx2` doesn't save when it was cancelled.

The nightly `release-binaries` run (03:17 UTC) builds `nx2` without publishing to keep those caches close to `nx2`'s head. It skips a commit that already has a successful `nx2` build.

## Linux PGO profile

`linux-x86_64-pgo` is the `linux-x86_64` build compiled by clang (`PGO_LLVM_VERSION`) with `-fprofile-use=eglantine.profdata`. That profile was trained on Eglantine's tree, so on this one it covers only the functions that still match. It was trained against libstdc++ 14 or later (it holds `std::vector::_M_realloc_append`, which GCC 13's headers lack).

A profile names a file-local function (static, or in an anonymous namespace) by the path of its source file. The job passes `-mllvm -static-func-strip-dirname-prefix=N`, with N computed in the source root as

```sh
strip_n=$(( $(printf '%s' "$PWD" | tr -cd / | wc -c) + 1 ))
```

so the build names those functions from `src/`, and a profile trained with the same option in any checkout matches the runner's. It is an internal LLVM option, verified with clang 23.1.6; if a later LLVM drops it, the build fails on the unknown option.

`eglantine.profdata` was trained without the option, so its local functions were named by its author's checkout (`/home/Djihad/Eglantine/...`) and matched nothing. Its 9,676 local names were rewritten to source-root paths with `tools/pgo/remap_profile_paths.py` (`--map '/home/Djihad/Eglantine/build-gen/=build/release/' --map '/home/Djihad/Eglantine/='`, with `llvm-profdata-23`). The counts are unchanged. On the same tree, the missing-profile warnings fell from 35,793 to 27,812. Functions that lost data rose from 6,181 to 6,547 (with counts: 1,806 to 1,926), because local functions that changed since training are now found and reported as changed instead of missing. Of the 476 local functions among its 3,000 hottest, 368 had no data before and 421 match now. Use the same script for any profile trained without the option.

An older profile only produces warnings, and code it never reached is compiled as in the normal build. The job summary, and the notice in the job log, count functions whose code changed since training (hash mismatches, template and inline functions included through `-mllvm -no-pgo-warn-mismatch-comdat-weak=false`, which changes only diagnostics) and missing-profile warnings (`-mllvm -pgo-warn-missing-function`, one per function and translation unit the profile has no entry for). It warns when the missing-profile count is 0, because the flags that report them did not reach the build and the summary would show nothing. It also warns, without failing the job, when the missing-profile count passes `PGO_MISSING_MAX` or the functions that lost data with counts pass `PGO_MISMATCH_MAX`. The Windows job counts the same way.

The limits are 3000 and 100. A profile trained here, in one checkout and built in another, gave 1,282 missing-profile warnings and one function with counts lost (`lichii-cmd`'s `main`, which shares the name of `lichii`'s). The Windows profile had lost 336 functions with counts, and about half of its gain, a week after it was trained (#2526). So 3000 leaves room for new code, and 100 flags a profile before it has lost much. Both committed profiles are far past both limits, so every run warns until they are retrained. The missing-profile warnings, one per function and translation unit, make the build log much longer with a stale profile.

Training and the job must agree on three things, or functions lose their profile data as "hash mismatch" warnings:

- **The clang build.** The job installs `clang-$PGO_LLVM_VERSION` from apt.llvm.org, which keeps only the newest snapshot of each major, so the exact build cannot be pinned without the install failing once it moves. The job prints it, and warns when it differs from `PGO_CLANG_BUILD`, the build that trained the profile. That is empty for `eglantine.profdata`, whose build is not known. A profile trained here uses the job's package (an Ubuntu 24.04 container with apt.llvm.org's `llvm-toolchain-noble-$PGO_LLVM_VERSION`) and sets `PGO_CLANG_BUILD` to it.
- **The standard library headers.** A function's hash covers the std:: code inlined into it, and clang compiles against the newest GCC it finds. The job passes `--gcc-install-dir` for GCC `PGO_GCC_MAJOR` to compiling and linking, prints the GCC it selected, and fails early if that GCC's headers are missing. It is 14 for `eglantine.profdata`, the newest GCC on the image, which clang picked by itself before the pin; the job installs it, so an image without it cannot stop the release. A profile trained here sets it to the GCC it was trained with. A release build of a fork of this job was compiled against libstdc++ 14 with a profile trained against 13, and lost the profile of 308 functions, among them the renderer's state updates and the macro engine.
- **The configuration.** The training build uses the job's CMake options and Release build type; only `LICHII_BUILD_TAG` and `LICHII_USE_PENDING_RELEASE_NOTES` may differ, as they change no code the profile covers.

**Measure the binary the job builds.** A measurement that backs a profile, or a change to how the job builds, is taken on a binary built with the job's own steps, on the job's runner image or in a container shown to hold the same toolchain: the same clang build, the same standard library headers, and the same source paths the profile keys use. The same flags on another machine are not enough. The fork's build above was measured on a build that used GCC 13's libstdc++, while the runner's clang used GCC 14's, and the measurement could not show the 308 functions the published package lost. Compare the job's PGO summary (hash mismatches and missing-profile warnings) with the measured build's: a difference means the measurement was not of the job's binary.

A profile ages with the tree. Once one trained here is committed, retrain when the summary's count of functions that lost data with counts passes `PGO_MISMATCH_MAX`, or names code that matters: that count, not the number of commits, is the signal.

## Windows PGO profile

`windows-x86_64-pgo` is the `windows-x86_64` build plus `-fprofile-use=lichii-windows.profdata`. The profile is an LLVM indexed IR profile from clang-cl, so its function names use the MSVC ABI. Linux's `eglantine.profdata` uses Itanium names, and clang-cl cannot use it. The committed profile comes from about six minutes of Ocarina of Time gameplay. Code that run never reached gets no profile data, so other games gain less.

A profile older than the source only produces warnings. Functions whose code changed since training lose their profile data and are compiled as in the ThinLTO build. Retrain when those warnings cover code that matters, or when the LLVM version changes. clang-cl reads only the indexed format its own LLVM writes, so use the version that `tools/windows/install-llvm.ps1` installs. The job passes Linux's warning flags, so its summary and limits count the same things.

File-local functions are named as on Linux. The job passes `-mllvm -static-func-strip-dirname-prefix=N`, with N counted on the Windows form of the source root (`cygpath -m "$PWD"`, one more than its `/` count), so the `<path>;` prefix starts at `src\`. MSVC-ABI names have a second copy of the path: clang-cl names an anonymous namespace `?A0x<hash>@`, where the hash is the low 32 bits of the xxh3 of the main source file's path. The job passes `-fmacro-prefix-map=<root>/=`, which LLVM 23 applies before hashing. clang-cl 22.1.8, the version CI uses, hashes the path as CMake passed it, so these names still contain `D:\a\Lichii\Lichii\`. Every Windows runner, and so every `pgo_train` build, uses that same path. A profile trained in another checkout with LLVM 22 loses its anonymous-namespace functions unless it is remapped.

The committed profile was trained in `C:\lx\src-PGO`, with the build in `C:\lx\build-instr-PGO`, and without the strip. Its 12,650 local names were rewritten with `tools/pgo/remap_profile_paths.py` (`--map 'C:\lx\build-instr-PGO\=build\release\' --map 'C:\lx\src-PGO\=' --anon-prefix 'D:\a\Lichii\Lichii\'`, with LLVM 22's `llvm-profdata`, the script needing Python's `xxhash`). 3,745 of them are anonymous-namespace names. On nx2 69cbd3a06b, the original profile gave 1,646 functions that lost data (696 with counts) and 30,882 missing-profile warnings. Adding the strip alone changed nothing (1,648, 696 and 30,880), because the profile's keys still held the training path. With the rewritten profile, missing-profile warnings fell to 20,914. Functions that lost data rose to 1,790 (758 with counts), because changed local functions are now found and reported as changed. Of the 464 local functions among the profile's 3,000 hottest, 419 had no data with the original profile. With the rewritten one, 444 match and 20 report changed code.

Retrain as in [Training a PGO profile](#training-a-pgo-profile).

## Training a PGO profile

A profile is trained on the tree that will be released, and the release is built from that same commit. Each profile needs a device run with the game: an instrumented build counts what the gameplay executes.

1. Run `release-binaries` on the branch with `pgo_train` set and `publish_release` cleared. It builds only `linux-x86_64-pgo` and `windows-x86_64-pgo`, with the release jobs' toolchain, CMake options, strip and prefix map, replacing `-fprofile-use` with `-fprofile-generate -fprofile-update=atomic`. It saves no compiler cache, and its artifacts are named `lichii-<platform>-instrumented-<commit>`. For Linux, note the `clang-23 package build` line in the "Install clang for PGO" step.
2. On the device, use a portable user directory, and set `LLVM_PROFILE_FILE=<dir>/lichii-%m-%p.profraw` (`%p` gives each process its own file). Play the scenes the profile should cover, about six minutes, and exit through the menu: counters are written only when the program exits normally. The Windows package comes from a Windows PC. The Linux AppImage needs a Linux machine with a real GPU: lavapipe exercises the wrong code.
3. Merge with the LLVM that built the binary: `tools/pgo/merge-profile.sh <llvm-profdata> <profile> <dir>`. For Linux, use `llvm-profdata-23` from apt.llvm.org (`PGO_LLVM_VERSION`), writing `eglantine.profdata`. For Windows, use the `llvm-profdata` of the LLVM that `tools/windows/install-llvm.ps1` installs (22.1.8), writing `lichii-windows.profdata`. A raw profile can be merged on any host with that LLVM. The script prints the totals and refuses a profile whose local functions are keyed by an absolute path.
4. Commit the profile. For Linux, set `PGO_CLANG_BUILD` to the package build from step 1 and keep `PGO_GCC_MAJOR`.
5. Run `release-binaries` without publishing on that commit. Both PGO notices should be far under `PGO_MISSING_MAX` and `PGO_MISMATCH_MAX`. Then publish the release from the same commit.

## Release naming

| Kind              | Tag                    | Release title                            | GitHub Release flag                |
| ----------------- | ---------------------- | ---------------------------------------- | ---------------------------------- |
| Stable            | `vX.Y.Z`               | `Eglantine vX.Y.Z`                       | Not a pre-release; marked latest   |
| Release candidate | `vX.Y.Z-rcN`           | `Eglantine vX.Y.Z-rcN`                   | Pre-release                        |
| Daily             | `daily-YYYYMMDD`       | `Eglantine Build DD/MM/YYYY`             | Pre-release; replaces same-day tag |
| Branch / PR       | `branch-<slug>-<hash>` | `Eglantine Branch: <PR title or branch>` | Pre-release; rolling               |

Only stable and RC publications send the optional Discord notification. Daily and branch releases do not.

## How SCM version metadata reaches CMake

The local `setup-build` action writes the four root-level files consumed by the repository's `GetSCMRev` CMake module: `GIT-COMMIT`, `GIT-REFSPEC`, `GIT-TAG`, and (for stable/RC only) `GIT-RELEASE`. This avoids depending on tags being present in shallow checkouts or on a named branch being available in detached PR checkouts.

Stable and RC builds get `GIT-RELEASE`, so CMake marks them as release builds. Daily and branch builds omit that file and are configured with `NIGHTLY_BUILD=ON`; stable and RC builds are configured with it off. The project currently disables the update checker in the CI build flags. The SCM/update-server template still contains upstream Eden URLs; do not enable the updater until those URLs are intentionally migrated to Eglantine's own service.

## Troubleshooting

- **`ci` or `bump-version` is missing from Actions:** confirm its workflow file is on the repository's default branch.
- **Scheduled builds never appear:** confirm `ci.yml` is on the default branch, scheduled Actions are enabled, and the run has not been disabled after 60 days of public-repository inactivity. Schedule times can also be delayed by Actions load.
- **The version push is skipped:** check the `VERSION` syntax and whether `vX.Y.Z[-rcN]` already exists as a tag/release. A duplicate is skipped, not rebuilt.
- **Release notes step fails:** ensure the matching `## [X.Y.Z]` section in `CHANGELOG.md` contains at least one non-blank entry.
- **Bump workflow cannot create a PR:** enable “Allow GitHub Actions to create and approve pull requests”, or create the release PR manually.
- **Mac app fails on an older OS:** check the effective minimum OS of Homebrew dylibs. The project's CMake deployment target is 15.0, but dependencies built on a newer runner can raise the effective runtime requirement.
- **A branch pre-release remains after cleanup:** run Actions → `cleanup-branch` → Run workflow to sweep orphaned branch releases.
