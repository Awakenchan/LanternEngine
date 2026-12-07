# Native frame rate

The frame rate is the engine's (`gpu/shim/engine/frame_rate.cpp`), not byte lists the start applies before
boot the way shadPS4 applies patches. With `LANTERN_FRAMERATE` on (Engine switches, the default) and the
verified 1.09 executable, the start leaves the frame-rate lists out (`LANTERN_FRAMERATE_FROM_ENGINE=1`, Windows
`start/patches.cpp`, Linux `run.sh` and `scripts/patches.py`) and the engine writes the frame timer's mode, the
frame-time cave, the limiter, the steps and the sprint fix itself from `frame_rate_lists.inc` (each write
checked against the eboot's own bytes; a write another patch already changed is left to it), then runs
everything below. Off, the start writes the lists as before and the engine works on top of them.

## Why

0.9.37 wrote fixed per-frame values for the chosen rate. When the game did not hold that rate, game time
slowed by the same factor: a player at 120 FPS running 52-60 saw slow ragdolls and "anti-gravity" corpses,
one at 60 running 27-45 played in slow motion, frame generation at a 120 cap (the game near 60) slowed
stamina regeneration. The uncapped list kept 1/60 steps at any rate and the 90 list 1/60 at 90.
Windows and Linux also differed: only the Windows start rescaled the steps for 120 and 144.

## Sites

`tools/re/frame_rate_sites.py` builds `gpu/shim/engine/frame_rate_sites.inc` from the shipped 60, 90 and
uncapped lists and the 1.09 eboot (`--write`; without it, it checks the shipped table):

| Kind | Sites | Value at rate r |
|---|---|---|
| Step | 57 code immediates and 19 constants that every list sets to 1/60 (1/30 in the eboot) | 1/r |
| HighStep | `0xF383CA`, `0x4D29170` | 1/r above 60, else the game's 1/30 |
| CountSixth, CountThird | `0x1929676`, `0x192C405` | r/6, r/3 frames |
| Three, NegThree | `0x4CF6420` (four), `0x4D27FD4`, `0x4D27FE0` | ±3/r |
| EaseDistance, EaseChase | `0x4D25E68`, `0x4D25E94` | 1 - 0.9^(30/r), 1 - (29/30)^(30/r) |

Checked readers of what changes every frame (1.09 eboot): the camera eases at `0x183AF8C` and `0x183E2B2`
(follow camera `0x183AC60`, `x += (target - x) * w`); the ±3/r pair at `0x1D084F5`-`0x1D0854C` (a fade at
`[rbx+0x578]` stepped and clamped); the 3/r vector at `0x192C57D` (`(new - old) * k` into `[rbx+0xD0]`); the five
`vmaxss` floors at `0x12E596A`-`0x12F6992` (a duration of at least one frame). The step constants read only by
one-time setup (`0x1935C56`, `0x19369B4`, the eight parameter registrations from `0x1C1FF25`) take the target's
value. Two step constants read once a frame by menus (`0x4D26C9C`, the equipment screen's character preview, and
`0x4D270E4`, the shop's tab animation: TargetStep) stay at the target, as the lists set them.

Four loads read the frame's time (the 60 FPS++ slot) at every rate above 30, as bbhost's kFrameTimeSites
(`LANTERN_FRAMERATE_FRAME_TIME_LOADS=0` leaves them): the lock-on target bank's refresh accumulator (`0x16A4416`),
the ragdoll/clip drive's first path (`0x1915F65`; the lists already point its other two at the slot), and the grass
wind's force and time (`0x27149EA`, `0x2714B26`): the force takes the authored 1/30 and the wave time the frame's,
so the bend no longer shakes with each frame's length. Each is checked against the eboot's bytes first.

The Havok AI world step (`0x1E2BCBF`, the step-info `{0x52EFD40, dt}` handed to `0x1DCDAD0`) stays a code step at
1/rate by default. bbhost points it at its frame-time slot, which holds the clamped measured frame time; ours
(`0x535A908`) does not: the 60 FPS++ cave (`0x2018E3D`) stores the clamped time in the main step-info only and keeps
`slot += 0.15 * (clamped - slot)` in the slot (`0x2018E9E`, the weight at `0x36BC000`), an eased average.
`LANTERN_FRAMERATE_AI_STEP=1` writes bbhost's load anyway (checked against the game's code first; the step site at
`0x1E2BCD7` is then left). In the eboot and in each of our three lists (60, 90, Uncap) the cave's store at
`0x2018EAE` is the only instruction that writes the slot; bbhost's copy of the 60 list stores the clamped time
there instead. The eased slot adds up to the characters' time within `(slot now - slot at start) / 0.15`, at most
0.22 s however long the run, and trails a rate change by about six frames; the code step follows the held rate
only past 10% (a game holding 110 at a 120 target keeps 1/120, 8% slow). It stays off by default until a play run
with it on.

The camera's stick turn is per second at every rate: the follow camera's update (`0x143AC60`) adds
`dt * stick * speed` to its pitch and yaw (`0x143CDEC`), with dt the camera manager's own argument, passed on
unchanged at `0x1436C00` and `0x1436E15`. Its chases are shares a frame tuned for 30 FPS, set once by its constructor
(`0x143A0E0`): the lock-on and auto turn's angle chase (`+0x240`, read at `0x143C30F` and `0x143C784`), the character's
and the wanted point's chase (`+0x198` at `0x143BA97`, `+0x1A4` with `+0x154` at `0x143BC79`), the pitch return
(`+0x1A8`), the fast turn's pitch (`+0x23C`), the LockCamParam blend (`+0x330`) and the lock-on view offset (`+0x288`),
so above 30 they settle r/30 times as fast in time. `LANTERN_CAMERA_TIMING=1` converts all but `+0x288` to the
frame's length, as bbhost's follow camera does (bbhost also leaves `+0x288`); `+0x1A4` is converted after the follow
weight raises it toward 1 (`+0x1A4 + (1 - +0x1A4) * +0x154`, hooked at `0x143BC9B` before the broadcast), as bbhost's
`src/decomp/camera/follow_camera.cpp`:835. It is off since beta 29, which brought back the original camera; the
launcher's "Camera keeps 30 FPS feel at high frame rates" turns it on, and the Insert menu (FPS counter, Camera keeps
30 FPS feel) switches it during the run. The distance and chase-rate eases follow the frame (EaseDistance, EaseChase).

Four constants the lists set to 1/60 keep the game's 1/30 at every rate (GameStep), as Kyo's 1.3 list and bbhost
do: `0x4C88688`, read once (`0x11CA3F9`) to turn a length into a count of 1/30 s frames, and the clip floors
`max(t, 1/30)` at `0x12F06F1` and `0x12F6992`, which guard data durations (a clip's length then split into its
frames), so at 1/target the shortest clips ran a half (60) to a quarter (120) of their length; and `0x4D28418`, read once
(`0x1A2973D` in `0x1A293B0`, the image's addresses) to turn an attack hit's lifetime, a param's count of 1/30 s frames
(`+0xC2`; 10000 s without one), into seconds, so at 1/target hits lasted a half (60) to an eighth (240) of their time
(bbhost's `tools/fps_sites.py`:58-61 keeps it 1/30 as a duration). `0x4D27720`, the menu's auto-repeat interval in
seconds (eight loads in `0x181F270`), keeps 1/30 too, as bbhost (`tools/fps_sites.py`:61); at 1/r the menus repeated
r/30 times as fast. The three floors at
`0x12E596A` (`0x4CAD65C`-`0x4CAD664`) are per-frame and follow the rate.

Three constants the game reads once a frame follow the frame time every frame, as bbhost's redirected loads
(`src/engine/frame_rate_dt_loads.inc`:4 and 12-15); each has that one reader, so the constant is written in place:
the movement controller's momentum (`0x490B5B0`, four lanes of 0.95 kept a frame on the body's X/Z, read at
`0x1A4ABCA`): 0.95^(30/r), KeptShare; the attack hitbox velocity (`0x4902F10`, `0x4902F70`, four lanes of 30, read at
`0x1860CC3` and `0x1861281`: this frame's movement times 30 is its speed a second, which the lists held at 60): r,
PerSecond; and the targeting ring (`0x4925840`, 30, read at `0x12AB623` for the slot, delay x 30, and `0x12AB6CF` for
the overflow, k/30): r, PerSecond. Before, the momentum stayed 0.95 a frame at every rate (a jump's carry shrank above
30), the hitbox speed was half at 120, and the ring's delays ran r/30 times as fast.

The rest of bbhost's redirected loads that read a value a frame (`frame_rate_dt_loads.inc`:5-6, 9-11, 17-19 and
26) follow the frame time the same way. Each constant has one load, checked against the eboot, so it is written in
place: the sprint wall test's x0.8 blocked and x1.2 free a frame (`0x4926334`, `0x4926338`, read at `0x1514C4D` and
`0x1514C77`): 0.8^(30/r) and 1.2^(30/r), WallBlocked and WallFree; `SprjWorldAiManager::TickLua`'s timer before a full
GC of the AI Lua state (`0x4925940`, -1/30 a call at `0x12DC848`): -1/r, AiGcTick; a state-table fade (`0x49280AC`,
`0x49280C0`, +-0.05 a frame at `0x193251E` and `0x193259B`): +-1.5/r, FadeIn and FadeOut; remote enemies' and players'
movement (`0x4926440` at `0x1523A12`, `0x4926478` at `0x1525982`) and a physics-driven bone's impulse (`0x49275E8` at
`0x180F15E`), this frame's distance times 30: r, RemoteRate; and YEBIS's frame time (`0x492979C`, 1/60 at
`0x21D6AE2`): 0.5/r, YebisFrame. The sprint wall test's own speed (line 16, `0x1514C24`) is the sprint fix's, which
divides by the frame time.

The 90 list's store at `0x1CBDB42` (`mov [rbp-0x84], 0.0125` over the load of `[rbx+0xE0]`) is undone: the
function at `0x1CBDB20` (`0x18BDB20` in the image) accumulates a per-second stat change of the character (rate x
`[rbx+0xE0]`, whole units added at `+0x134` and capped by `+0x138`), and `ChrIns+0xE0` is the character's frame
step (its update passes it as the step at `0x18E5EF0`). The fixed 0.0125, and the 1.125/r the engine wrote, ran it
12.5% fast at every rate; Kyo's 1.3 list and bbhost leave the game's load.

Code immediates are checked by the four bytes before them, constants by a plausible range for their
kind; a site that holds neither is left alone and counted in the log.

## At run time

- Installed with the other engine features when a list's frame-time cave (`0x2418E3D`) is in the image.
  The game's own 30 FPS (no list) is left alone.
- Every value is set for the target: `BB_FPS` (60, 90, 120, 144) or the uncapped limit (the display's refresh; 60 when no display gives one, as bbhost's `src/engine/uncapped_limit.h`:20 and 28-31).
- Each game frame (the frame-time manager hook, `0x2434770`), the constants follow the frame time the list's
  cave measures (`0x575A908`), clamped to [1/target, 1/30].
- The code immediates and counts follow the rate the game holds: up after 30 frames, down after 120, never
  down on a 30 FPS stall (loading screens). They are written through the hook layer's `WriteCode`.
- Engine switches: `LANTERN_FRAMERATE` (native frame rate) and `LANTERN_FRAMERATE_FOLLOW` (steps follow the rate
  held; off keeps every value at the target), both on.
- The blocked-movement check (`0x1514C24`, the "Sprint Fix" list) is written at every rate above 30, 60 included,
  whether the engine or the start writes the lists: the game multiplies this frame's distance by 30 and calls the
  hunter blocked below 1 m/s, which at 60 FPS meant below 2 m/s and cut the movement to half (see
  `notes/ground-stuck-high-fps.md`). `LANTERN_FRAMERATE_WALL_SPEED=0` leaves 60 FPS as before.
- The steep-ground slide (`0x1A46BC0`) adds 1.0 m/s a frame (`0x5128370`) while the ground is steeper than 35
  degrees and decays it by 0.65 a frame (`0x5128374`); both follow the frame time like the data steps:
  `30 / r` and `0.65^(30 / r)`. `LANTERN_FRAMERATE_SLOPE=0` leaves the game's per-frame values.
  The gain is not spread over frames but given at the console's sampling: the game's own 1.0 on a frame where a
  1/30 s tick has passed and 0 between ticks (`LANTERN_FRAMERATE_SLOPE_TICK`, on; 0 gives `30 / r` every frame; the user saw the legs stay out of the elevator step with it, 2026-11-09).
  The ground trace at 120 FPS showed the per-frame check holding the hunter on a step's corner for 15 frames
  (pushed back within 8 ms), against 1-3 frames at 30, and the legs 3-10 cm further into the step
  (`notes/ground-stuck-high-fps.md`, Part 4).
- The physics world (`0x17F99D0`, the hknp step input at `0x17F9B71`) steps with the same time the characters
  get each frame: the flipper's measured time (`+0x264`), at least its shortest step (`+0x18`), at most the game's
  1/30 (`0x4926364`), the frame cave's own clamp. Held at 1/target it ran slower than the characters whenever the
  game fell below the target, and a hunter riding an elevator shook against its floor. The code goes in the
  lock-failure print the uncapped list also uses (`0x17F9CA9`, its branch at `0x17F9BDE` made a nop). Every rate,
  uncapped and a Custom limit included: there the room replaces the uncapped list's own, which held the world at
  most 1/60, so below 60 FPS it ran slower than the characters. `LANTERN_FRAMERATE_WORLD_STEP=0` holds it at 1/target
  (uncapped: the list's room).
- Uncapped's limit is the display's refresh rate when the engine starts (at most 960; 60 when it cannot be read, as bbhost's headless run), as
  bbhost runs Uncapped; a Custom limit is its own number. The presenter holds uncapped to the same refresh, Immediate
  presents included (`BB_CAP_TO_REFRESH=0` keeps the old unlimited presents), so on 360 and 480 Hz displays the steps
  match the real frame time.
- Uncapped and a Custom limit run as a fixed rate at their limit, as bbhost's Display-Limited and Custom do: every step
  is set for the limit and the four pacer target stores (`0x2034845`, `0x203485F`, `0x2034883`, `0x20348B8`) hold
  1/limit instead of the uncapped list's 0, so the game waits for the limit in play and in cutscenes and the frame cave
  never gives a step shorter than the steps are set for. `tests/test_frame_rate_rules.cpp` (with mutants) checks
  uncapped at 60, 144, 240, 500 and 1000 FPS, 360 and 480 Hz displays, a Custom 144 and 45, and swinging frame rates.

## Live steps (tried, taken out)

42 of the code immediates are an update's step: `mov dword [rbp+d], 1/30` into a struct whose first field is the
step-context vtable (`0x56EFD40`, at `[rbp+d-8]`), passed by `lea rsi, [rbp+d-8]` to the call that follows
(`frame_rate_sites.py` checks the pattern: ContextStep). Stubs that wrote the eased frame time into them every
frame were tried on 2026-10-28: with the frame rate swinging (30-120 FPS) the player shook on elevators, as the main
step takes the measured time. They follow the held rate like the other code immediates, as in the build where
elevators were right. Making them live again needs the main step's own (measured) time, checked first.

## The main step

The task step `0x2418D20` (after the frame-time manager `0x2434770`, once a frame) builds the main step
`{0x56EFD40, dt}` at `[rbp-0x40]` and passes it at `0x2418E6B`; the frame-time cave stores the measured frame
time there (clamped), while the other systems read the eased time at `0x575A908`. Giving the main step the eased
time as well (with a 6% snap to the target) was tried on 2026-10-28: at 47-57 FPS the player shook on elevators,
so the main step keeps the measured time, as in the build where elevators were right.

## The engine's writes match the start's

`tests/test_frame_rate_native.py` builds the image both ways at 60, 120 and 144 FPS (the start's lists with its
120/144 rescaling and camera eases, and the engine's own writes and values) and requires every byte to match.
It caught the one difference that made players shake on elevators: the step at `0x1BF9B74` (the uncapped list
replaces its instruction, so a table built from all three lists missed it) stayed 1/60 at 120 FPS. The table is
built from the 60 and 90 lists; that step stays at the target, as the start set it.

## Next stages

1. The frame timer, the limiter and the 30 FPS rates (`STEP_THIRTY_*`) from the engine, changeable while
   playing (the overlay's frame rate).
2. The XML frame-rate lists retired: the start no longer writes them.
3. Charged attacks, ladders, elevators and the Moonlight Greatsword's beam checked at 60, 90, 120 and uncapped
   against beta 9.
