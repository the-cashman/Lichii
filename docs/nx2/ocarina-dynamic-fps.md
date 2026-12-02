# Ocarina Dynamic FPS add-on

`Dynamic FPS by Dark (built-in)` is a game Add-On, enabled by default for Ocarina.
It targets title `0400486024DEC000`, module `main`, build ID
`E0F3CCFAF50065AE4EA01EB5AEB13B1A45DA3348` only. Max Resolution remains a
separate Add-On, on by default except on macOS: most Macs' GPUs can't hold its
2560x1440 docked render, so there the game keeps its own 1920x1080 until it is
turned on. Either can be turned on or off independently in Add-Ons; the
existing disabled-add-on configuration persists that choice (a disabled
default-on add-on is stored by name, an enabled default-off one as `+<name>`).

## Credit and source

Dark, an Eglantine developer, wrote the routine. This port preserves the call and
120-byte routine from Frizti's `oot-gather-fix` commit
`765659af4ccb7201d1145c57f3b45ce84653cea0`. That commit explicitly states that
Dark gave permission to bundle it. Frizti supplied the built-in integration.
CTGL's #299 changed one instruction: the delta cap is `CNTFRQ / 10` instead of
`CNTFRQ / 20`.

The routine's SHA-256 is
`0afb4af10a78bb49372e6807fc5b71d9fa99d828b7625f0fab7429fc66a4b1e6`
(`3c15dfb57f748328ad7d1c1675941dc2ace32a5e7b10907368ceac6a9a8c5ee1` before the
cap change).
The call's SHA-256 is
`e4d3f65ad1b568b557f02b9a087a9c304240ac70d6ef474dac83a1f97737515e`.
This port adds original-byte and memory-layout guards, and
transactional validation before writing either record.

## Verified original layout

An independently extracted original `main.text` has SHA-256
`f71eb7b75b11dcc8d955f3f6e987a098573288d9ce41aa22a96272541e858c5f`, matching
the text hash in its NSO header. Its instruction at module offset `0x6E6CC4`
is `28 18 20 1E`, or `fdiv s8, s1, s0`. The patch replaces it with
`bl 0x3C46200` and executes the original division first in the new routine.
The enclosing function saves and restores its return address. The continuation
does not consume the routine's clobbered scratch registers or flags before
intervening calls or redefinition.

The original text ends at `0x3C461D0`; read-only data starts at `0x3C47000`.
The routine occupies `0x3C46200` through `0x3C46277`, in executable alignment
padding, not original text. `AppLoader_NSO::LoadModule` zero-initializes the
module image before copying segments and rounds the text mapping to a page.
The loader checks that this space is still zero-filled executable padding
before installing the routine.

Data ends at `0x4D46B80` and BSS ends at `0x4EA0000`. The routine stores its
previous timestamp and smoothed delta at `0x4E9FE00` and `0x4E9FE08`. The
loader requires both words to fit BSS and remain zero-initialized. These
checks establish addressability and initialization, not exclusive ownership
of that storage throughout gameplay.

Any changed user-mod bytes in either patch record or the timer state take
precedence over the entire built-in patch. An incompatible build, original
instruction, layout, or truncated module leaves both patch records untouched.

## Water ripple passes

The ripple simulation (compute shaders `fb4203a7d928ed42` then `e2ce39e630ce65f3`,
256x256 ping-pong textures) sets its pass count at `main+0x475F8` as
`iterations * (int)step`, with `iterations` 6. Truncation is harmless at the
original step of exactly 1.0, but any step below 1.0 runs no passes: at 120 fps
the ripples stop, and the grid origin that follows the player keeps moving with
no pass to apply the shift. Measured before this patch at the save in Zora's
Domain, frames that ran the simulation out of 10: no patch 10, FPS Unlock capped
at 60 fps 4 (step 0.998 to 1.003), FPS Unlock at about 99 fps 0.

Both built-ins replace that `fcvtzs` with `bl 0x3C46300` and drop the `mul` that
followed it. The routine adds `iterations * step` to a remainder kept per water
object, runs the rounded whole number of passes and keeps the rest, with at least
one pass whenever the step is positive so the origin shift is always applied. A
paused game (step 0) still runs none. The final pass `6a7f45ab293a93b1` was never
affected.

The remainders live in 8 slots of 16 bytes from `0x4E9FE10` (the water object
from `x21` at the patch site, then the remainder as a float), with the next slot
to reuse at `0x4E9FE90`. An object without a slot takes the next one in turn, so
two water objects drawn in the same frame don't pull from one shared fraction.
The timer state is 0x98 bytes from `0x4E9FE00`. The routine is 148 bytes at
`0x3C46300-0x3C46393`, clear of the Dynamic FPS routine at `0x3C46200` and of the
ultrawide caves at `0x3C46400` and up. It uses w8, x9-x12 and s0-s2, none read
by the game again before it writes them.

## Timing limits

The routine reads `CNTPCT_EL0` and `CNTFRQ_EL0`. After its first call, it caps
the timestamp difference at `CNTFRQ / 10`, or 100 ms, then smooths it by adding
one eighth of the signed difference from the previous smoothed value.
It calculates `s2 = (smoothed_ticks / CNTFRQ) * s1`. It replaces the original
`s8 = s1 / s0` only when `s2 > 1.03 * s8`.
The original code selects `s1` as 30 or 60 and converts the integer field at
`x21 + 0x2C8` into `s0`, so the result is a frame-step scale, not seconds.

This is not a promise of correct game speed at every frame rate. It retains
the original step as a floor, caps long frames, and smooths changes. Actual
gameplay speed and the runtime value of that frame-rate field still require
live validation.

In Lichii, `CoreTiming::GetClockTicks` scales the counter for CPU Boost and
Overclock, while Dynarmic's advertised counter frequency stays unchanged.
Boost uses a 1.7 multiplier and Overclock uses 2. Enabling core-speed
synchronization can further divide the counter by the configured speed limit.
Those settings alter the elapsed seconds this routine calculates. CPU Clock
Normal and an unscaled counter are prerequisites for evaluating its timing;
the Add-On does not change global clock behavior or automatically override
the user's settings. Correct gameplay speed with the Add-On is unverified.

## Default frame pacing

Both Ocarina FPS built-ins use the vsync timer, whose `nx2_frame_rate_limit`
defaults to 60 Hz. FPS Unlock does not opt into display-driven pacing, so a
high-refresh monitor cannot raise the default game rate when `fps_limit` is 0.
Explicit timer-rate overrides still apply; existing settings are not reset.

In #2049, keeping FPS Unlock enabled and limiting the emulator to 60 FPS resolved
stuck battle music, skipped song notes and Epona's missing jump animation. The
BGM callbacks on the sound gate's skipped frames (below) fix the battle music.
Keeping the default at 60 is still a mitigation for the song notes and Epona's
jump; users with a higher configured rate should keep the 60 FPS limit until
those are resolved.

## FPS Unlock: sound manager at 60 Hz

`FPS Unlock (built-in)` lowers the step below 1.0 above 60 fps (0.5 at 120 fps).
The game's sound engine expects at least one whole 60 fps step per update: its
fade and delay timers and parameter ramps count updates from the step it is
given. With less, some sounds are not released when an area unloads; they pile
up until the game's voice budget is full, and then most new sounds and the
music stop until a restart (sword swings, spin and jump attacks, swimming,
area and shop music; #716, #1092).

The sound manager job at `0x415300` (phase in `w2`: phase 0 reads the step and
updates the sound engine, phase 1 follows) is entered every frame. FPS Unlock
replaces its first instruction, `pacibsp`, with `b 0x3C46800` (124-byte gate)
and its step load at `0x415334`, `ldr s0, [x8, #0x10]`, with `bl 0x3C46280`
(16 bytes, returns `max(step, 1.0)`). In phase 0 the gate runs the job as before
when the step is at least 1.0. Below that it adds the step to an accumulator
at `0x4E9FEA0` and runs the job only once a whole step has built up, keeping
the remainder. Other phases follow that frame's decision
(flag at `0x4E9FEA4`). So above 60 fps the sound manager runs at 60 Hz with
whole steps and sound still follows real time; at 60 fps and below nothing
changes. FPS Unlock's timer state grows to `0xA8` bytes to cover both words.
Dynamic FPS never lowers the step below 1.0 and does not include the gate.

The gate and step clamp are in the executable padding after the text. On skipped
frames the branches at `0x3C46854` and `0x3C46878` run only the BGM callbacks, so
combat and area music can transition on every frame (#2036, #2049). The stub scans
the phase 0 list (`S+0xE0/+0xE8`) for `game::Bgm` (vtable `0x4BD67C8`) or the
phase 1 list (`S+0xF0/+0xF8`) for `game::BgmSub` (vtable `0x4BD7840`), where
`S = *[main+0x4E84E08]`. It calls vtable slot `+0x28` with flag bit 0, then
reloads the list and calls slot `+0x30` on matching objects with that bit clear.
`game::Bgm` reads the raw step at `T+0x10/+0x18`, where `T = *[main+0x4E94B20]`.
The rest of the sound job and its step clamp still run at 60 Hz above 60 fps.

The stub uses seven zero-filled alignment slots within `.text` at `0x17803A4`,
`0x1780864`, `0x17808C4`, `0x1780AE4`, `0x1780D64`, `0x1780EA4`, and `0x1781044`.
FPS Unlock checks the original bytes in each slot before it applies any records.

## FPS Unlock step counters

`FPS Unlock (built-in)` also corrects four counters through a shared fractional
step accumulator. `Dynamic FPS by Dark (built-in)` keeps its
original records and does not install these fixes. Addresses below are `main`
module offsets.

| Hook | System | Without the fix | Fix |
|---|---|---|---|
| `0xA68300` | Pickup window count-up | Truncating a step below one stalls the displayed count. | Advance by accumulated whole ticks. |
| `0x3293410` | Ocarina playback tick | Truncating a step below one stalls playback. | Advance by accumulated whole ticks. |
| `0x2F53268` | Step rate manager countdown | `max(round(step), 1)` per frame runs fast above 60 fps. | Decrement by accumulated whole ticks. |
| `0x53F914` | Ambient wave phase | Counting frames makes the phase run fast above 60 fps. | Accumulate the raw step instead of adding one. |
| `0x3296B08` | Scarecrow's Song recording, a note or gap held | `trunc(step)` is often 0 at 60 fps and always above it: lengths come out short or zero. | Advance by accumulated whole ticks. |
| `0x32926C8` | Scarecrow's Song recording, the last note | The same cut leaves the eighth note with no length; the song stops after its first note (#1730). | Advance by accumulated whole ticks. |

The last-note hook adds to the elapsed counter at `+0x265FC` of the ocarina manager. Hookshot
keys the recording and the playback tick to that same counter, so they share one remainder slot. The recording's second
cut at `0x3296DA4` (added to `w12`) is left alone. Hookshot found both sites (`f_832b6840`
and `f_832b2690` in its `nx2/oot_patches.py` `WHOLE_SITES`, GPL-3.0); the stubs here are our own.

The helper takes the counter address in `x13` and step in `s0`, returning ticks
in `w13`. Each of 16 slots retains a fractional remainder. A new or evicted
slot returns `max(trunc(step), 1)`; reused addresses inherit the stored fraction.
More than 16 interleaved counters can therefore fall back to that minimum.

The stubs occupy `0x3C46900` (40 bytes), `0x3C46928` (40 bytes), `0x3C46950`
(48 bytes), `0x3C46B60` (60 bytes), `0x3C46AB0` and `0x3C46AD8` (40 bytes each); the
128-byte helper starts at `0x3C46980`. All are guarded zero-filled executable padding. The hitstop hook
validates all 44 original bytes through `0x2F53294`, including the instructions
the stub skips. Any changed hook, cave, state byte, or user mod in a record
skips the entire FPS Unlock patch transactionally.

The movie frame count stub at `0x3C46BC4` (56 bytes) uses the same helper and slots.

FPS Unlock keeps two state ranges. `0x4E9FE00..0x4E9FEA8` (end exclusive) is Dark's timer
state, the water slots (through `+0x98`, cave `0x3C46300`) and the sound gate (`+0xA0..+0xA8`,
caves `0x3C46280` and `0x3C46800`). The step state is `0x4E9EE00..0x4E9EF10`: a replacement
index at `+0`, then 16 slots of `{u64 counter address, f32 remainder, pad}` at `+0x10`. Both
must be zero-filled BSS, or the whole patch is skipped.

## FPS Unlock and cheats

Until build 228 the ambient, turn speed and movie stubs sat at `0x3C46A00..0x3C46AA8` and the
step state at `0x4E9FEB0..0x4E9FFC0`. tomvita's MyNXCheats for this build (also used by the
cheatvm mod) write their code to `0x3C46A00..0x3C46AAC` and `0x3C46CC0..0x3C46DB0` and keep
flags at `0x4E9FF80..0x4E9FF94` and `0x4E9FFA0..0x4E9FFB0`, so "No damage" overwrote the
ambient stub and the game crashed (#1873). Those three stubs now sit at `0x3C46B60..0x3C46BFC`
and the step state at `0x4E9EE00`, clear of every cheat we found.

The executable padding `0x3C461D0..0x3C47000` has no byte that no known mod uses: IPS and
pchtxt mods (ultrawide, HUD, cheat menus, first person, co-op) cover all of it. That is safe
for them, since a mod that changes any byte of a built-in's records makes the built-in step
aside. Cheats write after the game loads, so the built-in can't tell. The new stubs take bytes
that only mods already overlapping the cloth routines at `0x3C46B00` use, and stop before the
ultrawide and save-profile caves at `0x3C46C00`. The KaeGae registry
(Kabosune/oot-remake-modding, `registry/e0f3ccfa.toml`) lists `0x4E9A4C8..0x4EA0000` as BSS
the game never references; the only claims below `0x4E9F000` are at `0x4E9A4D0..0x4E9A4E0`.

When a built-in applies, the loader also reads the enabled cheats and logs a warning for each
static store (opcode 0, region main) into one of its records or state ranges, naming the cheat,
the patch and both ranges:

```
Cheat "No damage" writes main+0x3c46a00..0x3c46a34, which built-in patch "FPS Unlock (built-in)"
uses for its code at main+0x3c46a00..0x3c46a3c. ...
```

The cheat still runs. The enabled cheats run as one program, so the scan reads them in that order
and a register one cheat sets carries into the next. A store's offset register is followed
through unconditional static loads (`40000000`). Stores whose offset register anything else may
have changed, and stores inside loops, are not followed.

## FPS Unlock movie frame count

A movie player counts its updates that show a picture: `add w8, w8, #1` at `0x3B5C7C8` on its
count at `+0x2F8`. A cutscene that plays a movie reads that count as its timeline's time
(`0x3B3EC10` returns it as a float), and the timeline places the cutscene's voices, overlays and
its end by it. The movie's picture and sound follow the clock, so at a step of 2 (30 fps) the cues
come at half speed and at 0.5 (120 fps) at twice the speed, and they drift from the picture and the
voices: the sages' lines play over each other (#1474, likely the post-credits in #1572).

`FPS Unlock (built-in)` branches at `0x3B5C7C8` to 56 bytes at `0x3C46BC4`, which adds the
shared step helper's whole ticks for the counter's address instead of one. At 30 fps that is 2 per
update; at 120 fps it alternates 0 and 1; at 60 fps it stays at 1 apart from the odd 0 or 2 when
the measured step drifts around 1.0. The movie start path's own `+1` at `0x3B5C90C` stays.
Dynamic FPS by Dark keeps its original records, so with FPS Unlock unchecked
the cutscenes still drift at 30 fps.

The site and the time-based count follow Hookshot's movie frame count (issue 1742, GPL-3.0). Its
notes say the timeline fires the events between its previous frame and the new one, so whole ticks
above 1 skip no cue, and at steps of 1 and 2 it measured every narration line and rumble as at 60 fps.

## FPS Unlock ground velocity

The character controller compares a frame-rate value with `100.0` in three places; above it
(`b.gt` at `0x13A070`, `0x13D710` and `0x389AC2C`) it scales its ground's velocity by `0.1`
(`0x3E40FB4`). Over 100 fps a moving platform then slides away under the player.
`FPS Unlock (built-in)` replaces the three branches with `nop`. `Dynamic FPS by Dark (built-in)`
never exceeds 60 fps and leaves them alone. Measured on the Deku Tree B1 raft: the applied
velocity was 0.100 of the ground's at steps below 0.6 and 1.000 at steps of 0.627 and above.

## FPS Unlock turn speed

The turn action at `0x261E8E0` (`ExecuteASApproachStickX`; Gohma steers with it while walking)
keeps a turn speed per 60 Hz frame at `+0x24`. It ends by clamping that speed to the change it
applied this frame times the frame step (`fmul` at `0x261EB18` and `0x261EB1C`). The change already
carries the step, so below a step of 1 the speed decays by step² every frame. At 150 fps Gohma then
steered at 0.045 rad/s instead of about 1 rad/s and walked into the wall of her room.

`FPS Unlock (built-in)` branches at `0x261EB18` to 40 bytes at `0x3C46B9C`, in guarded zero-filled
executable padding. Below a step of 1 the bounds become ±(applied change / step), which keeps the
speed; at 1 and above the routine runs the game's two instructions. The hook record checks both
replaced instructions, so a user mod at either one skips the patch. Measured live at step 0.65 with
the fix: 0.94 rad/s median while she walks on the ceiling, matching 0.75 to 1.1 rad/s at 60 fps.

## FPS Unlock cloth and wind time step

The cloth update (Havok cloth: clothes, hair, and `hclSimpleWindAction`, whose phase is
`time += dt`) builds its time step as `T[0x168] * T[0x1C0] * (1/60)` (`T = *[main+0x4E94B20]`),
without the frame step at `T+0x10`. Above 60 fps each frame still simulates 1/60 s, so cloth and
wind run fast (twice as fast at 120 fps). Four sites load the 1/60 constant before the multiply:
`0x14632C` (`ldr s0`), `0x2AB804` (`fmov s0, w8`), `0x2C207A4` (`ldr s0`) and `0x2C2208C` (`ldr s2`).

`FPS Unlock (built-in)` replaces each with `bl` to 48 bytes at `0x3C46B00` (result in `s0`) or
`0x3C46B30` (in `s2`), which return the game's step / 60 at `T+0x18`, capped at 4/60.
At a step of 1 the result is the original constant bit for bit. Below 60 fps, cloth now advances
with the rest of the game instead of lagging behind movement. This applies only with FPS Unlock;
Dark's Dynamic FPS is unchanged. The routines use x16 and x17. The prior above-60-fps fix was
checked in Kakariko by restoring the original bytes at about 86 fps, which sped up cloth again.
The drifting dust fog (full-screen shader `3ddfb1d7a854c849`) needs no fix: its time, written at
`0x478338`, already advances by wind speed / 120 times the frame step.

## Tests

The `[patch_manager]` tests call production `PatchManager::PatchNSO` with
synthetic module images and real IPS/IPS32 user mods. They cover default-on and
disable behavior, title/module/build gates, original-byte and layout
guards, truncated inputs, all-record user-mod precedence, and Max Resolution,
including its macOS default and explicit choices on every platform.
The `[addon_config]` tests round-trip the production configuration reader and
writer, including legacy configurations and repeated enable/disable cycles.

Run them from a clang/Ninja test build with:

```sh
cmake --build build --target tests --parallel 4
build/bin/tests '[patch_manager],[addon_config]'
```
