# Fire Emblem: Fortune's Weave 60 FPS and dynamic FPS modes

`Fire Emblem: Fortune's Weave: 60 FPS mode` writes 60 into the game's own target frame rate.
Gameplay then runs at 60 FPS with its normal speed, instead of the game's shipped 30 FPS.

`Fire Emblem: Fortune's Weave: dynamic FPS up to 120` paces frames and adjusts the target
between 30 and 120 FPS to keep step-based gameplay near real time. If the PC can't sustain
30 FPS, gameplay slows down. See [Dynamic FPS up to 120](#dynamic-fps-up-to-120).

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
target frame rate, as nxnative's host does. The 60 FPS mode patches no game code; the dynamic
mode changes one instruction sequence above 60 (below).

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
   mode, and writes the emulator's target when it differs: 60, or 30 while frames stop fitting.

   The 30/60 choice comes from the existing `Nx2FrameInterval::Controller`, which measures the
   time between presents and already drives Hyrule Warriors' dynamic FPS. Fortune's Weave
   constructs it with a 1.12 drop threshold (about 53.5 FPS) because its logic steps by the
   target: a frame rate 10–17% short is a 10–17% slowdown. At 30 the game presents every second
   vblank and steps 2.0, which keeps normal game speed if the PC can sustain 30 FPS. Turning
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

3. **Settings** (Game Settings > Graphics, the `Fire Emblem: Fortune's Weave` section, which only
   this game's settings show): `60 FPS mode` (`fe_60fps`, off by default). The 30 FPS fallback
   is always on while the mode is on; there is no separate setting for it. Next to it,
   `Dynamic FPS up to 120` (`fe_dynamic_fps`, off by default, takes effect when the game
   starts) takes precedence over the 60 FPS mode.

## Limits

- The scan follows nxnative's pattern; on v131072 it found 57 readers and the store of 30
  (nxnative reports 55 of 59 with its narrower window), which is enough. A build that changes
  the pattern and is not `DB93B0125F485060` logs `target frame rate not found` and leaves the
  game at its own rate.
- The fallback measures about a second of presents before it drops, so a scene that becomes
  heavy at once can play briefly in slow motion.
- Turning a mode off puts back the value the game last wrote, as far as reading the field back
  can tell. A game write of the value the mode had written (a menu's 60 while the mode wrote 60)
  looks like no write, so turning the mode off in such a menu puts back gameplay's 30: the menu
  then runs at 30 FPS at normal speed until the game next writes the field. Telling the writes
  apart would need a patch at the game's own stores.
- Above 60 FPS: see [Dynamic FPS up to 120](#dynamic-fps-up-to-120).
- Movies are not capped separately. nxnative's tests with this field at 60 played the AV1
  movies; if a cutscene's picture rate is lower than the target, the scene may play at the wrong
  speed. Report it with a log if seen.

## Measured

On an RTX 4070 Ti at 1× in the first battle map: 60.0009 FPS over 300 presents (16.6 ms, range
14–19 ms), with the log's 600-present windows at 0 of 600 at 30 FPS. The 1× title screen held 60
after its shaders compiled; its heavier loading moments dropped to 30 and returned to 60.

## Dynamic FPS up to 120

`fe_dynamic_fps` (Game Settings > Graphics, the game's own section) adjusts the target to
what the PC can sustain, from 30 to 120 FPS. At 30 the game already takes its largest step
(2.0). If the PC delivers only 25 frames per second, step-based logic advances about 33 ms
per 40 ms frame, or **83% of real time**.

The game starts its frames on the Switch 2 vsync event, so the mode raises that event to
the top of the range it may use (below) when `nx2_frame_rate_limit` is lower (a higher limit is
kept): 120 Hz with the default range and no cap, where the log says `nx2:vi2 vsync rate: 120 Hz`;
90 Hz with an FPS limit of 90; not at all when the range ends at 60. This happens only when the
loader found the target frame rate, so a game build the scan doesn't recognise keeps the user's
limit and its own rate.

What the mode may use (`Loader::FpsTarget::Limit`, `Nx2FortuneWeave::Mode` in `nx2_gsv.h`):

- **Above 60 only with both of the loader's patches**, the result list step and the talk text
  (below). When the loader didn't apply either of them (the original words differ, the talk
  stub has no room, or a build other than `DB93B0125F485060` that the scan found), no target
  above 60 is written: the dynamic range becomes 30 to 60 and the vsync event isn't raised. The
  log says `result list step not found ... targets stay at 60 or below` or `talk text reveal at
  ... left as is: <reason> ... targets stay at 60 or below`, and `120 fps asked for, at most 60:
  the loader did not apply its result list and talk text patches`. Both patches leave the game
  as it was at 30 and 60, so one that applied without the other changes nothing. A talk text
  mismatch turns off the modes above 60 rather than only the text fix, because above 60 it would
  bring back text at up to twice the speed (below).
- **The FPS limit** (`fps_limit`, or `EDEN_NX2_FPS_LIMIT`) is a cap on presents: the present path
  holds every game's presents to it. For this game the mode also keeps the target it writes (the
  step the game counts) at or under the limit, so the game keeps its speed at the capped rate. A
  limit at or below the range's floor makes it a fixed rate at the limit with the usual 30
  fallback. Below 30 no target fits (the game's slowest step is 2.0): the mode is off, the game
  keeps its own targets, and the present path still holds presents to the limit, so the game runs
  slower than real time, as it does at such a limit without the mode.
- **The online speed lock** (Nextendo, `Settings::OnlineSpeedLocked`) holds the vsync event and
  the FPS limit at 60 for live game connections. The dynamic and fixed modes beyond 60 are off
  while it holds; the 60 FPS mode keeps working at 60 Hz. The vsync timer reads the lock again at
  every tick, so the rate goes back to 120 Hz when the lock ends.
- **VTX-HLE** (the opt-in graphics path) presents without `nx2:vi2`, which writes the target and
  holds the frames. Neither the 60 FPS mode nor the dynamic one runs there: the game keeps its own
  targets, and the vsync event stays at the user's limit.

These can change while the game runs (except the loader's patches, decided when it starts); the
dynamic controller then starts again for the new range. The dynamic mode paces every present
itself, so the speed limit (slow or turbo) doesn't apply to it, as with any frame rate limit
other than 60 Hz.

### What the game does with a target above 60

Read from the code of build `DB93B0125F485060`:

- The display rate `+0x1d8` is written once, in the graphics object's constructor (60), and read
  only by the present: `min(+0x1e0, 60 / min(60, target))` is 1 for any target of 60 or more, so
  it never needs changing. Above 60 the emulator, not the game's swap interval, sets the pace.
- There are 76 loads of `+0x1dc` (61 through the global, 15 through a register holding it). All
  but the present's are `60.0 / target` in float. Seven convert the result back to an integer;
  six of those stay right with a step below 1 (they accumulate fractions, or turn a duration into
  frames as `duration / step`). One doesn't: `game::telop::ListResultMenuBase`'s count step
  (`max(1, (int)step)` at main+0x17885f8, the camp and training result lists) would count twice
  as fast at 120. Above 60 only, the loader keeps that step fractional: `fcvtzs w8, s0` becomes
  `fmov s8, s0`, and the clamp's `csinc` and the `ucvtf` become `nop` (the same value as before
  at 30 and 60). It checks the four original instruction words first and leaves them alone if
  they differ; then no target above 60 is written (see above). The patch is tried only when a
  mode above 60 is set as the game starts.
- The talk window (`game::talk::Seq`'s text step, main+0x1154310) never reads the target: it
  reveals its text 3 characters per frame (`mov w1, #3` at main+0x11546b4 and main+0x1154754,
  then `bl` main+0x115d330, which moves the reveal marker in the string by that many characters;
  0x400 while a button skips ahead). That is 90 characters a second in the game's own 30 FPS
  mode, 180 in the 60 FPS mode and 360 at 120 (measured below). Above 60 only, the loader
  (`PatchTalkText` in `loader/fps_target.h`) sends both calls through a stub in the zero
  padding after `.text` that, for `w1 = 3`, passes the word after the stub instead; it checks
  the six expected instruction words inside `.text`, that the padding is zero and still in the
  code segment's executable mapping, and that every branch reaches its target first, and leaves
  everything alone otherwise (then no target above 60 is written, see above). nx2:vi2 sets that word at
  every present to the frame's share of 180 characters a second at the target it writes
  (`TalkTextFor`: 1, 2, 1, 2 ... at 120, 6 at a dynamic fallback of 30; a share of 0 skips the
  call), so the text runs at the 60 FPS mode's speed at any target. While no mode above 60 is in
  effect (off, the 60 FPS mode, a range capped at 60, the online speed lock) it holds the
  game's 3, written at once even while the game's frame object is unavailable; each new
  vi2 session writes the word at its first present, whatever an earlier one left there. The word lives in
  `.text`'s padding because `.bss` ends on a page boundary: no guest-writable byte is left in
  the image. The box's open and close animation and the portrait are not frame-counted.
- `app::time::Manager` (main+0x180eea0) adds the real elapsed time when a frame took at least
  `step + 0.1` 60 Hz frames, else the step. A frame shorter than its step still counts a whole
  step, so uneven frames (a short catch-up frame after a slow one) run that part of the game ahead
  of real time. Measured: a floating, unheld rate at 110-120 FPS ran the game 3.5-5 % ahead. That
  is why the dynamic mode holds every frame.

### The controller (`src/core/hle/service/nx2_fe_dynamic.h`)

- Each present is held to the previous release plus `1000 / rate` ms, so frames are even. The
  step the game counts (`1000 / target`, an integer target) can differ from the frame: by
  rounding (target 93, a 10.75 ms step, in a 10.6 ms frame) and by the payback below.
- The rate follows the game's work time (the time from one release to the next present): the
  80th percentile of the last 32 frames, plus 3 % and 0.3 ms. It goes down at once and up by at
  most 1 % a frame, between 30 and 120.
- The target written for the next frame is the one whose step matches the hold plus 1/8 of the
  carried error (real frame time minus the `1000 / target` the game credited), so integer
  rounding and late frames are paid back. Targets stay within the range: time the game ran ahead
  at the top rate stays carried (at most 33.4 ms) instead of being paid back with a target above
  the top, and 30 is a floor (the game's own slowest step is 2.0). Frames over 100 ms (loads) are
  not caught up.
- For a frame shorter than `step + 0.1` 60 Hz frames, `app::time::Manager` counts the step like
  the rest of the logic, so the carried error covers both, whether the frame is shorter or longer
  than its step. They differ only for a frame late by more than that: `app::time::Manager` counts
  its real length, the rest the step. The error follows the step logic, so its payback runs
  `app::time::Manager` ahead by those frames' lateness; not paying it back would leave the step
  logic behind by as much instead. A model of both clocks in the unit tests: no difference with
  even work, 0.3-5 % ahead with the jittery loads tried. Not measured in the game: the guest
  timing below can't tell the two clocks apart.
- Every 600 presents the log has `Fire Emblem: Fortune's Weave dynamic FPS: last 600 presents
  target mean ... paced at ... fps, carried error ... ms, unpaid since start ... ms`.

### Testing overrides

- `EDEN_NX2_FE_TARGET=dynamic[:<min>:<max>]` turns the dynamic mode on with another range;
  `EDEN_NX2_FE_TARGET=<fps>[:<fallback>]` (e.g. `100`, `120:90`) writes a fixed target, held to
  `1/target` per present when it is below the vsync rate, with the fallback controller dropping
  to the second rate (default half). No rate below 30, the game's slowest target: a lower
  fallback or dynamic floor is ignored, and the default fallback is at least 30. Either overrides the settings, and the vsync event is raised
  to the top rate as above.
- `EDEN_NX2_FE_SWING=<period ms>:<fps>` makes every other period's frames take at least
  `1/<fps>`, as if the game had that much more work, to check that the rate follows the load.

### Measured

RX 7900 XT (RADV), Ryzen 7 5700X3D, Linux; headless gamescope at 120 Hz; a scripted battle (four
enemy phases with fights); n = 1 run per row unless noted.

**This branch** (docked 1x, `nx2_frame_rate_limit` 60, which the mode raised to 120 Hz; frame
rate from the emulator's 600-present log lines over the 260 s battle):

| Mode | FPS | 600-present windows (min-max FPS) | GPU busy |
|---|---|---|---|
| dynamic (`fe_dynamic_fps`) | 80.6 | 34 (72.5-108.4) | 69 % |
| fixed 120 with the usual half-rate fallback | 60.8 (sat at the 60 fallback) | 25 | 64 % |
| fixed 120, fallback 119 (`EDEN_NX2_FE_TARGET=120:119`, about what the build does unheld) | 82.3 | 36 | |

The dynamic mode reached 98 % of the build's unheld rate; how high it goes depends on how fast
the emulator runs the game.

**After the rebase onto `nx2` and the review fixes** (same setup; FPS from the 600-present log
lines from the start of the battle to the end of the run; game speed from guest call-stack timing
against two 60 FPS mode runs at 60 Hz, as under **Game speed** below, with a local sampler build
of the same code; the two reference runs differ by 0.3 % pooled, up to 4 % in a single phase):

| Mode | Vsync | FPS | Game speed vs the 60 FPS mode |
|---|---|---|---|
| dynamic | 120 Hz (raised from 60) | 81.6 (the previous version, counted the same way: 80.5) | not measured cleanly: at this frame rate the scripted battle diverged from the references in two of four phases; the two that matched gave slopes of 0.995 and 1.038 |
| 60 FPS mode, `nx2_frame_rate_limit` 120 | 120 Hz | 59.5 (each present held to 1/60) | slope 1.010 / 1.008, median ratio 1.002 / 0.998 |
| dynamic capped at 60 by the FPS limit (the 30 to 60 range a build without the loader's patches gets) | 60 Hz | 59.5 | slope 1.027 / 1.024, median ratio 1.017 / 1.009 (1-2.7 % behind) |

The logs show `result list step kept fractional`, the vsync rates above, `dynamic FPS mode on
(30 to 120 fps)` (or `(30 to 60 fps)` with `120 fps asked for, at most 60: the FPS limit`) and
`60 FPS mode on`.

**Second review round**, the dynamic mode's game speed again (same setup and sampler build; n = 1
per row): in each run 3 of the 4 enemy phases matched the reference runs (950-1100 event pairs),
and the fourth diverged.

| Mode | FPS | Game speed vs the 60 FPS mode (matched phases) |
|---|---|---|
| dynamic, docked 1x | 78.2 | slope 0.989 / 0.990: events about 1 % sooner |
| dynamic, handheld 1x | 79.3 | slope 0.988 / 0.990 |
| fixed 80 (`EDEN_NX2_FE_TARGET=80:79`), a control at the same rate | 75.8 | only phase 1 matched (slope 0.983 / 0.977) |

Two dynamic runs at this rate also matched each other (slope 1.000). Events about 1 % sooner fits
the `app::time::Manager` effect above (an inference: this timing can't tell the two clocks apart).
At about 80 FPS every event of a phase also comes about 1.3 s sooner after the End Phase input in
all these runs, the fixed 80 one included; that offset is constant through the phase, so it is the
input's timing, not the game's speed.

**A development tree with other, unrelated performance changes** (FSR 4 upscaling, internal
resolution -> output; frame times from a per-present log):

| Mode | Resolution | FPS | p95 / p99 frame (ms) | GPU busy |
|---|---|---|---|---|
| 60 FPS mode | handheld 2x (1920x1080 -> 3840x2160) | 59.9 | 19.4 / 21.0 | 70 % |
| dynamic | docked 1x (1280x720 -> 2560x1440), 2 runs | 105.5 / 107.1 | 11.9 / 17.6; 11.5 / 14.3 | 76-77 % |
| dynamic | handheld 1x (960x540 -> 1920x1080) | 107.3 | 11.9 / 15.3 | 69 % |
| dynamic | handheld 2x | 93.7 | 12.7 / 17.0 | 93 % (GPU-bound) |
| fixed 100 | docked 1x | 98.4 | 12.2 / 16.6 | 72 % |
| fixed 120 | handheld 1x, 2 runs | 113.8 / 114.0 | 11.2 / 15.2 | 69 % |

On that tree, at 1x, the limit is the CPU side (the GPU command recording thread and the game's
main core), not the GPU. The dynamic mode's frame-to-frame changes were smaller than a fixed 100's (frames
differing from the previous one by more than 4 ms: 3.7 % vs 6.6 % docked) at about 7 % more FPS.
With `EDEN_NX2_FE_SWING=3000:70` the rate alternated between about 66 and 105 FPS every 3 s and
the carried error stayed within +-0.6 ms.

**Game speed.** Guest call-stack samples (every 2 ms) gave the time each of about 1,500 game
functions first ran in each enemy phase; the runs were compared pairwise with two 60 FPS mode
runs. Two 60 FPS mode runs differ by 0.3 %; a target of 60 on a 120 Hz vsync matches them. Higher
rates reach the same events slightly earlier: fixed 90 0.4-0.7 %, fixed 100 0.7-1.2 %, dynamic
1-2.7 % (plus 0.1-0.2 s at the start of a phase). The game's own 60 FPS mode is ahead of its 30 FPS
mode in the same way and by more (0.2-0.4 s at the start of a phase, up to 2.5 s after 20 s): the
game's sequencing advances in whole frames, so higher rates finish steps sooner. The unheld
floating rate ran 3.5-5 % ahead.

**Talk text** (on the development tree with the same talk text patch; every frame captured around
the two player-phase dialogues of the scripted battle; docked 1x; times in 60 Hz frames of game
time, the sum of `60 / target` over the presents; text rate = bright text pixels per game frame
between 10 and 90 % of the line; phase 1 / phase 2 dialogue):

| Run | Text reveal | Text rate | Box open |
|---|---|---|---|
| game's 30 FPS mode | 61.2 / 39.4 | 44.7 / 67.9 | 6.4 / 5.2 |
| 60 FPS mode | 30.6 / 19.7 | 89.5 / 135.8 | 6.2 / 5.1 |
| fixed 120, before the talk text patch | 14.8 / 10.5 | 180.6 / 272.5 (2.0x) | 4.9 / 4.3 |
| fixed 120, patched | 30.8 / 20.3 | 88.3 / 134.3 (0.99x) | |
| dynamic, before (the captures load it: targets 52-116) | - / 15.6 | - / 164.1 (1.21x) | - / 4.8 |
| dynamic, patched (targets 61-119) | - / 20.7 | - / 137.0 (1.01x) | - / 5.0 |

The box's open and close, and the wait before the window closes on its own (110-124 game frames
at 60 and 120), follow game time; the steps between box, portrait and text are frame-granular
(the text starts 10.6-12.8 game frames after the box starts opening at 120, 14.5-18.7 at 60). On
that tree a dynamic run with the patch and without captures kept the game speed of the earlier
dynamic runs (pooled slope 0.988 / 0.980 against the two 60 FPS mode runs). On this branch, a
dynamic run with the patch (docked 1x, same setup as above, no sampler) gave 80.1 FPS (39 windows,
66.8-119 FPS), and the log shows `result list step kept fractional` and `talk text reveal follows
the target (main+0x1154704, main+0x115475c: stub main+0x1a452f0, characters word main+0x1a4530c)`.
The text speed itself was measured on the development tree only.

**Live display.** One play session of the dynamic mode on a VRR TV found the faster talk text
(before the talk text patch). Nothing was measured on that display, and audio and the result
lists weren't specifically checked there.

**Not tested:** measurements on a real display or VRR (only a headless 120 Hz compositor), audio
sync (the runs had no audio output), later and larger maps (the swing test stands in for heavier
scenes), the result lists the result list patch is for (the scripted battle doesn't open them), other
text outside the talk window (battle quotes, cutscene subtitles), Windows, NVIDIA GPUs.
