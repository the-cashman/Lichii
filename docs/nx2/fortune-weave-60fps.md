# Fire Emblem: Fortune's Weave 60 FPS mode

`Fire Emblem: Fortune's Weave: 60 FPS mode` writes 60 into the game's own target frame rate.
Gameplay then runs at 60 FPS with its normal speed, instead of the game's shipped 30 FPS.

## The game's target frame rate

Fortune's Weave's graphics object is found through a global pointer and holds:

| Offset | Meaning | Shipped value |
|---|---|---|
| `+0x1d8` | display rate | 60 |
| `+0x1dc` | target frame rate | 60 in the title and menus, 30 in gameplay |
| `+0x1e0` | longest present interval | 5 |

The present asks for `min(+0x1e0, display / min(display, target))`, and 59 readers step the
game's logic by `60.0 / target` per frame. At 30 that is an interval of 2 vsyncs and a step of
2.0; at 60 it is an interval of 1 and a step of 1.0. Writing 60 therefore gives 60 FPS without
the 2× speedup of unlocking the frame rate (`Ctrl+U` / `EDEN_NX2_SWAP_INTERVAL`).

This is the mechanism nxnative documents for the title; its `dm/tools/fps_target.py` finds the
field by its readers rather than by a build address. The field was verified on build
`DB93B0125F485060` (v131072), where the global is `main+0x21e60d8`, the field is `+0x1dc`, and
gameplay sets 30 at `main+0x7bf1c0`.

## How other games' dynamic modes work

The emulator already has three shapes of game-specific frame-rate control:

- **Ocarina of Time** uses a built-in Add-On that replaces the game's frame-delta function with
  a routine returning real time, so the game itself can run at any frame rate. See
  [`ocarina-dynamic-fps.md`](ocarina-dynamic-fps.md).
- **Mario Kart World** has a native 1- or 2-vblank mode word. The loader patches the mode load
  to a fixed value, or to a stub whose word the present path switches between 1 and 2. See
  `src/core/loader/nso.cpp` and `UpdateMkwFrameMode` in `src/core/hle/service/nx2_gsv.h`.
- **Hyrule Warriors: Age of Imprisonment** reads a frame-interval global (1 or 2). The loader
  finds it, and the present path writes 1 or 2. See
  [`nx2_frame_interval.h`](../../src/core/hle/service/nx2_frame_interval.h).

Fortune's Weave is the third shape: the game owns the decision, and the emulator only writes its
target frame rate, as nxnative's host does. No game code is patched.

## Implementation

1. **Loader** (`src/core/loader/fps_target.h`, called from `nso.cpp`): scans `main.text` for the
   field's readers. A reader is

   ```
   ldr  sT, [xB, #field]
   scvtf sC, sT
   fdiv sD, sM, sC      ; sM = 60.0f, made by movz wK, #0x4270, lsl #16; fmov sM, wK
   ```

   where `xB` is loaded from a global (`ldr xB, [xA]`, `xA` made by `adrp` + `add`, or `adrp` +
   `ldr` through its GOT slot). A field with at least eight such readers and a store of an
   immediate 30 is the target; exactly one field must qualify. The scan needs no build ID and
   should survive a game update that keeps the engine. For build `DB93B0125F485060` the known
   offsets are preferred over the scan's result.

2. **Present path** (`UpdateFortuneWeaveFrameTarget` in `nx2_gsv.h`): after each present, reads
   the object pointer and the current target, remembers the value the game wrote when it changes
   mode, and writes the emulator's target when it differs:
   - 60 with the fallback off;
   - 60, or 30 when frames stop fitting, with the fallback on.

   The 30/60 choice comes from the existing `Nx2FrameInterval::Controller`, which measures the
   time between presents and already drives Hyrule Warriors' dynamic FPS. Fortune's Weave
   constructs it with a 1.12 drop threshold (about 53.5 FPS) because its logic steps by the
   target: a frame rate 10–17% short is a 10–17% slowdown. At 30 the game presents every second
   vblank and steps 2.0, so a slow PC keeps normal game speed instead of slow motion. Turning
   the mode off writes the game's own value back.

   With `nx2_frame_rate_limit` above 60 the vsync event is faster than the target, and the game's
   own interval (display 60 / target) can't ask for fewer frames than vsyncs. The present path
   then holds each present to `1/target` (60, or 30 at the fallback), so the mode keeps normal
   speed at such a limit. Without a mode the game runs fast at such a limit, as the setting's
   tooltip says.

   **Why 1.12 rather than Hyrule's 1.2:** 1.2 is 50 FPS. At 50–53 FPS this game's logic runs
   10–17% slow, because its step is `60 / target`, while 30 FPS with step 2.0 is normal speed.
   Fortune's Weave is turn-based, so it prefers the correct speed. 1.12 is also the mean a probe
   must stay under (`KeepAtOrBelow`); a drop threshold below it would drop, probe back into the
   band, and drop again. Hyrule Warriors keeps 1.2 because its action gameplay values the extra
   20 FPS over the 10–17% slowdown.

3. **Settings** (Graphics > Advanced):
   - `Fire Emblem: Fortune's Weave: 60 FPS mode` (`fe_60fps`, off by default);
   - `...: drop to 30 FPS when slow` (`fe_60fps_fallback`, on by default, only with the 60 FPS
     mode).

## Limits

- The scan follows nxnative's pattern; on v131072 it found 57 readers and the store of 30
  (nxnative reports 55 of 59 with its narrower window), which is enough. A build that changes
  the pattern and is not `DB93B0125F485060` logs `target frame rate not found` and leaves the
  game at its own rate.
- The game steps by its target whatever the real frame time, so with the fallback off a PC that
  can't hold 60 runs in slow motion. The fallback is the safe default. It measures about a
  second of presents before it drops, so a scene that becomes heavy at once can play briefly in
  slow motion.
- Above 60 FPS: see below (`EDEN_NX2_FE_TARGET`).
- Movies are not capped separately. nxnative's tests with this field at 60 played the AV1
  movies; if a cutscene's picture rate is lower than the target, the scene may play at the wrong
  speed. Report it with a log if seen.

## Measured

On an RTX 4070 Ti at 1× in the first battle map: 60.0009 FPS over 300 presents (16.6 ms, range
14–19 ms), with the log's 600-present windows at 0 of 600 at 30 FPS. The 1× title screen held 60
after its shaders compiled; its heavier loading moments dropped to 30 and returned to 60.

## Above 60 FPS: `EDEN_NX2_FE_TARGET`

`EDEN_NX2_FE_TARGET=<fps>[:<fallback>]` or `EDEN_NX2_FE_TARGET=dynamic[:<min>:<max>]` turns the mode on
(`fe_60fps` isn't needed) with another target. It needs a guest vsync at least as fast as the top
rate: `nx2_frame_rate_limit=120` in the game's settings (the vsync event starts the game's frames).

What the mode may use (`Loader::FpsTarget::Limit`, `Nx2FortuneWeave::Mode` in `nx2_gsv.h`):

- **Above 60 only with both loader patches** (the result list step and the talk text, below). When
  the loader didn't apply one of them (the original words differ, or a build other than
  `DB93B0125F485060` that the scan found), no target above 60 is written: the dynamic range
  becomes 30 to 60 and the vsync event isn't raised. The log says `... left as is: targets stay at
  60 or below` and `120 fps asked for, at most 60: the loader's result list or talk text patch did
  not apply`.
- **The FPS limit** (`fps_limit`, or `EDEN_NX2_FPS_LIMIT`) caps the range. A limit at or below
  the range's floor makes it a fixed rate at the limit with the usual 30 fallback; a limit below
  30 turns the mode off (the game's slowest step is 2.0, so no target fits; presents are still
  held to the limit).
- **The online speed lock** (Nextendo, `Settings::OnlineSpeedLocked`) holds the vsync event and
  the FPS limit at 60 for live game connections. The dynamic and fixed modes beyond 60 are off
  while it holds; the 60 FPS mode keeps working at 60 Hz. The vsync timer reads the lock again at
  every tick, so the rate goes back up when the lock ends.
- **The vsync event** rises to the mode's top rate when `nx2_frame_rate_limit` is lower (120 Hz
  for `dynamic`, 90 Hz with an FPS limit of 90).

These can change while the game runs (except the loader's patch, decided when it starts); the
dynamic controller then starts again for the new range, and the 600-present statistics window
starts again. Turning the mode off stops the dynamic pacing at once; putting the game's value back
waits until its graphics object is there. The dynamic mode paces every present itself, so the
speed limit (slow or turbo) doesn't apply to it, as with any frame rate limit other than 60 Hz.

**What the game does with a target above 60** (build `DB93B0125F485060`, read from its code):

- The display rate `+0x1d8` is written once, in the graphics object's constructor (60), and read only
  by the present: `min(+0x1e0, 60 / min(60, target))` is 1 for any target of 60 or more, so it never
  needs changing. Above 60 the emulator, not the game's swap interval, sets the pace.
- 76 loads of `+0x1dc` (61 through the global, 15 through a register holding it): all but the
  present's are `60.0 / target` in float. Seven convert the result back to an integer; six of those
  stay right at a step below 1 (they accumulate fractions, or turn a duration into frames as
  `duration / step`). One doesn't: `game::telop::ListResultMenuBase`'s count step
  (`max(1, (int)step)`, main+0x17885f8, the camp/training result lists) would count twice as fast at
  120. The loader patches it, only with `EDEN_NX2_FE_TARGET` above 60, to keep the step fractional
  (`fcvtzs w8, s0` -> `fmov s8, s0`, the clamp and `ucvtf` -> `nop`; the same value at 30 and 60),
  after checking the four original words; when they differ it leaves them and no target above 60 is
  written (above).
- The talk window (`game::talk::Seq`'s text step, main+0x1154310) never reads the target: it
  reveals its text 3 characters per frame (`mov w1, #3` at main+0x11546b4 and main+0x1154754, then
  `bl` main+0x115d330, which moves the reveal marker in the string by that many characters; 0x400
  while a button skips ahead). That is 90 characters a second in the game's own 30 FPS mode, 180 in
  the 60 FPS mode and 360 at 120 (measured below). The loader patches it, only with
  `EDEN_NX2_FE_TARGET` above 60 (`PatchTalkText` in `loader/fps_target.h`, checked against the
  expected instructions, left as is with a log line otherwise): both calls go through a stub in the
  zero padding after `.text` that, for `w1 = 3`, passes the word after the stub instead; nx2:vi2 sets
  that word every present to the frame's share of 180 characters a second at the target it writes
  (`TalkTextCarry`: 1, 2, 1, 2 ... at 120; a share of 0 skips the call). The 60 FPS mode's text
  speed at any target. (The word lives in `.text`'s padding because `.bss` ends on a page boundary:
  no guest-writable byte is left in the image for a carry.) The box's open/close animation and the
  portrait are not frame-counted (box open 5-6 game frames at 30, 60 and 120).
- `app::time::Manager` (main+0x180eea0) counts `elapsed` when a frame took at least
  `step + 0.1` 60 Hz frames, else the step. A frame shorter than its step still counts a whole step,
  so uneven frames run that part of the game ahead of real time.

**Fixed targets** (`EDEN_NX2_FE_TARGET=100`, `120:90`): the game gets that target; with
`fe_60fps_fallback` the `Nx2FrameInterval::Controller` drops to the fallback rate (default half) when
frames don't fit. With a vsync event faster than the target written, every mode (the 60 FPS mode
on a 120 Hz event too, and the 30 fallback) holds each present to 1/target: the game's own
interval can't ask for fewer frames than vsyncs, so it would step the target's distance at every
vsync and run fast.

**Dynamic** (`EDEN_NX2_FE_TARGET=dynamic`, default 30..120; `nx2_fe_dynamic.h`): the rate follows what
the PC holds and the game keeps real time:

- each present is held to the previous release plus `1000 / rate` (frames are even and never shorter
  than their step, for `app::time::Manager`);
- the rate follows the game's work time (80th percentile of the last 32 frames, +3 % and 0.3 ms):
  down at once, up by at most 1 % a frame;
- the target written for the next frame is the one whose step equals the hold plus 1/8 of the carried
  error (real frame time minus `1000 / target` credited), so rounding and late frames are paid back;
  targets stay within the range: time the game ran ahead at the top rate stays carried (at most
  33.4 ms) instead of being paid back with a target above the top, and `min` is a floor (the game's
  own slowest step is 2.0); frames over 100 ms (loads) are not caught up.
- The log line every 600 presents gives the mean, min and max target, the paced rate, the carried
  error and the time left unpaid (loads).
- `EDEN_NX2_FE_SWING=<period ms>:<fps>` (test) adds work to every other period so the rate swings.

### Measured (RX 7900 XT, 5700X3D, headless gamescope 120 Hz, fight route, FSR 4, production FE env)

| Mode | Internal -> FSR 4 | fps | p95 / p99 ms | GPU busy |
|---|---|---|---|---|
| 60 (production) | 2x (1920x1080 -> 3840x2160) | 59.9 | 19.4 / 21.0 | 70 % |
| fixed 120 | handheld 2x | 96.8 | | 95 % |
| fixed 120 | handheld 1x (960x540 -> 1920x1080) | 113.8 / 114.0 | 11.2 / 15.2 | 69 % |
| fixed 90 | handheld 2x | 89.4 | 12.8 / 17.3 | 90 % |
| fixed 100 | handheld 2x | 94.3 | 12.8 / 17.1 | 93 % |
| fixed 100 | handheld 1x | 99.1-99.3 | 12.0 / 14.8 | 69 % |
| dynamic | handheld 1x | 107.3 | 11.9 / 15.3 | 69 % |
| dynamic | docked 1x (1280x720 -> 2560x1440) | 105.5 / 107.1 | 11.5-11.9 / 14.3-17.6 | 76-77 % |
| dynamic | handheld 2x | 93.7 | 12.7 / 17.0 | 93 % |

At 1x the limit is the CPU side (GPU back thread ~72-79 % busy, guest core 0 ~70-76 %), not the GPU.

**Game speed** (guest call-stack samples, onsets of ~1500 functions per run over the four enemy phases,
compared with two 60 FPS runs; `~/repos/oot-bench/fe120/samptime.py`): two 60 FPS runs differ by 0.3 %;
target 60 on a 120 Hz vsync matches. Higher targets reach events slightly earlier: 90 0.4-0.7 %,
100 0.7-1.2 %, dynamic (held) 1-2.7 % over four runs (plus 0.1-0.2 s at the start of a phase). The game's own 60 FPS
mode is ahead of its 30 FPS mode the same way and more (0.2-0.4 s at the start of a phase, up to
2.5 s after 20 s): the game's sequencing advances in whole frames, so higher rates finish sooner.
An unheld floating rate ran 3.5-5 % ahead (`app::time::Manager` over uneven frames); that's why the
dynamic mode paces.

**Talk text** (every frame captured, `EDEN_NX2_FRAME_CAPTURE_EVERY=1` with `EDEN_NX2_FRAME_CAPTURE_GATE`,
around the two player-phase dialogues of the fight route; docked 1x; times in 60 Hz frames of game
time, the sum of `60 / target` over the presents; text rate = bright text pixels per game frame
between 10 and 90 % of the line; phase 1 / phase 2 dialogue):

| Run | Text reveal | Text rate | Box open |
|---|---|---|---|
| game's 30 FPS mode | 61.2 / 39.4 | 44.7 / 67.9 | 6.4 / 5.2 |
| 60 FPS mode | 30.6 / 19.7 | 89.5 / 135.8 | 6.2 / 5.1 |
| fixed 120, before the talk text patch | 14.8 / 10.5 | 180.6 / 272.5 (2.0x) | 4.9 / 4.3 |
| fixed 120, patched | 30.8 / 20.3 | 88.3 / 134.3 (0.99x) | |
| dynamic, before (captures load it: targets 52-116) | - / 15.6 | - / 164.1 (1.21x) | - / 4.8 |
| dynamic, patched (targets 61-119) | - / 20.7 | - / 137.0 (1.01x) | - / 5.0 |

The box's open and close, and the wait before the window closes on its own (110-124 game frames at
60 and 120), follow game time; the steps between box, portrait and text are frame-granular (the
text starts 10.6-12.8 game frames after the box starts opening at 120, 14.5-18.7 at 60 and
19.6-26.9 at 30; whole box 140 game frames at 120, 163-166 at 60, unpatched text included). With the patch, a dynamic
run without captures (docked 1x, 105.3 fps) kept the game speed of the earlier dynamic runs (pooled
slope 0.988 / 0.980 against the two 60 FPS runs).
