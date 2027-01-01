# Changelog

All notable changes to Eglantine are documented here. Each release's notes are taken from its
`## [X.Y.Z]` section (release candidates use the section of the version they are a candidate for).
New entries go under `## [Unreleased]`; `tools/ci/bump-version.sh` turns them into a version section.

## [Unreleased]

- Fire Emblem: Fortune's Weave: optional 60 FPS mode that writes the game's own target frame
  rate, with a 30 FPS fallback at normal game speed.
- Fire Emblem: Fortune's Weave: optional dynamic FPS mode (`fe_dynamic_fps`) paces frames
  from 30 to 120 FPS. Gameplay slows down if the PC can't sustain 30 FPS.
- Fix unit-test linking when the OpenGL shader backends are disabled.
- Fire Emblem: Fortune's Weave (Vulkan): write back GPU-written images the texture cache drops,
  as for The Duskbloods, which fixes the striped sky and white bloom after leaving a menu (#1951).

## [0.1.0]

- Initial release candidate
