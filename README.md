# QuicksilverVI 6.18

Quicksilver Powers for GTA VI 1.0.2.1 under the larp / VISE emulator.

**A + D-pad Left** (hold A, tap Left) toggles the world to `0.05x`. Jason's own
movement, animation and physics keep running at real time while everything else
crawls. If XInput is not available the chord falls back to **A + RB**.

While slow-mo is on, **D-pad Right / Left** raises / lowers Jason's speed in 0.5x
steps (1x real time by default, no cap); his animation follows at
`1 + 0.2 x (speed - 1)`.
**D-pad Down** (6.16) puts his speed back to 1x.

**6.5:** while slow-mo is on Jason's mass is multiplied (default **1000x**, about
97 tonnes) so his body alone hits like a train. Nothing applies a force: the mod
only scales the mass values the physics solver already uses, and puts them back
when the slow-mo ends.

**6.8:** while slow-mo is on, each hand carries a looped electric trail emitter
(`sp_ent_electric_spark_trail` from `ent_core`, tinted sky blue). It spawns particles per
metre the hand moves, so they are left behind as a trail; they live on the world's clock.
Stopped when slow-mo ends. `fx=0` turns it off.

**6.9:** the trail is sky blue (its colour keyframes are rewritten in the loaded `ent_core`
data, not tinted) and the smoke ribbon gets 10 bend points per metre the hand moves. Both
are put back 2 s after slow-mo ends (and on unload). In game the smoke turned sky blue but
the sparks stayed orange.

**6.10:** the sparks are GPU-simulated, so they read a keyframe texture baked into the asset
rather than the CPU keyframes. The colour texels of that texture are now written sky blue as
well and put back with the rest. Result: the write faulted, which also lost the smoke points.

**6.11:** the texture write is gone, so the smoke points are back. The sparks get a looped
colour tint of sky / baked orange, `(0.53, 1.67, 2.91)`. Only the sparks' colour behaviour
applies the tint; the smoke's does not.

**6.12:** the same emitter now runs on both feet as well (`SKEL_L_FOOT` / `SKEL_R_FOOT`), for
four in all. The diag line shows all four ids.

**6.13:** in slow-mo, any ped Jason touches goes limp and falls at once, however slowly he
is moving. The game's own player-impact ragdoll needs a minimum impact speed, so slow
contact only pushed peds or made them stumble. Each tick the mod:

1. Walks the ped pool for peds within 2 m.
2. Counts a ped as touched if `IS_ENTITY_TOUCHING_ENTITY` reports an overlap with Jason, or
   if its centre is within 0.7 m of his.
3. Unblocks a touched ped's ragdoll (`SET_PED_CAN_RAGDOLL` true, blocking flags cleared). This
   is not put back.
4. Requests an NM relax ragdoll through `_REQUEST_RAGDOLL_FOR_PED`
   (`{joaat("relax"), 1000, 2000 ms}`).

Jason's own body (1000x mass) does the knocking back. The diag line counts `knocked` /
`refused`, and the first 12 events are logged (`touch ragdoll - ...`). `SET_PED_TO_RAGDOLL`
was removed in 1.0.2.1, so it can't be used.

**6.14:** in slow-mo, Jason smashes through anything that can break or move, the way a car
does: fences, lampposts, beach chairs, boxes. A ped running into a fixed prop neither breaks it
nor uproots it, because the game drives prop breaking from vehicle impacts. So before, he stopped
dead however fast and heavy he was.

Each tick the mod sweeps nine synchronous line-of-sight probes ahead along his horizontal
velocity. The probes are three heights by three offsets across his path, reaching three of his
steps ahead, and they ignore Jason. When a probe hits an object that is not attached to anything:

1. `FREEZE_ENTITY_POSITION` false, then `SET_ENTITY_DYNAMIC` true.
2. `BREAK_ALL_OBJECT_FRAGMENT_BONES`. This does nothing if the object is not a frag.
3. `ACTIVATE_PHYSICS`.
4. `SET_ENTITY_VELOCITY` with his velocity, in world units, so the object flies off at his speed
   in the slowed world.

The probe then carries on past that object. Map geometry, peds and vehicles end a probe. Pieces
that break off are objects of their own and get the same treatment when a probe meets them. Each
object is launched at most once per real second; after that his own 1000x-mass body carries it.
The diag line adds `smashed`, and vise.log logs the first 16 smashes with their model hashes.

Some fences and walls are map geometry rather than props. Those have no entity, so they still
stop him.

**6.15:** the ground stick (5.8) now runs on every one of his steps in slow-mo. Before, it ran
only on steps longer than the game's largest (1/15 s). At the lowest speed setting his step is
about 1/18 s, so the stick never ran there ("published 0" in every window). Solver push-outs of
up to 7 m/s upward then launched him, and he was airborne 7-11% of the time. It now lets go only
when he is 2 m above standing height (was 1 m). Jumps, the 0.6 s after X, climbing, vaulting,
ladders, swimming, parachuting and real drops ahead (the ledge test) still let go as before.

**6.17:** in slow-mo, Jason's punches, kicks and pushes launch people. His animation runs in
real time, so a strike that looks normal is moving 20x faster than anything in the slowed world,
but the game's hit reaction ignores that. Each tick the mod:

1. Samples both hands and both feet (`GET_WORLD_POSITION_OF_ENTITY_BONE`). A limb's velocity is
   its displacement over the real tick.
2. While `IS_PED_PERFORMING_MELEE_ACTION(him, -1, 0)` is true (any action of his melee task),
   checks whether a limb's path this tick passed through a nearby ped's body. The body counts as
   0.4 m around the ped's centre line, from 1.0 m below its coords to 0.9 m above.
3. Unblocks and requests the hit ped's ragdoll (NM relax, as in 6.13).
4. On the first 3 ticks the ped is ragdolling, sets its velocity (`SET_ENTITY_VELOCITY`) to the
   striking limb's velocity in world units. That is the limb's fastest sample in the last 0.15 s
   divided by the world scale (0.05), so the body leaves at the speed the limb is seen moving.
   A 10 m/s kick launches at 200 m/s world.

The diag line adds `melee launched / lost / free`:

- `lost`: victims that never started ragdolling within 1 s.
- `free`: ticks where a limb went through someone outside a melee action. This shows whether
  pushes count as melee actions.

vise.log logs the first 12 launches (limb, limb speed, launch speed, direction), each with the
victim's velocity read back a tick later, to confirm the game kept it.

**6.17 result (log):** 25 peds were launched, 2 were lost (ragdoll refused) and there were 9
free contacts. Strikes measured 2-25 m/s real, which is 34-499 m/s world. The velocity read back
a tick later tops out at about **80 m/s**: the game clamps a ragdoll's speed there.

**6.18:** vehicles and objects get the same treatment. During a melee action, each limb's path
this tick, extended 0.15 m past the bone to reach the knuckles and toes, is cast as a probe that
ignores Jason.

- A vehicle the probe hits gets the strike velocity.
- An object the probe hits, if it is not attached to anything, is first freed as in 6.14
  (unfrozen, made dynamic, fragments broken off, physics activated). It is then launched and
  marked so that 6.14's sweep does not overwrite the launch with his own velocity.

The same entity is launched at most once per 0.25 s real, so a strike seen over two ticks
launches it only once. The diag line adds `vehicles` and `objects`. Launches share the first-12
log with peds, with the read-back a tick later.

## Build and install

```
build.bat
```

Needs Visual Studio 2022 (it calls `vcvars64.bat`). It compiles `main.cpp`
against the headers in `include\` into `quicksilver.asi`. Close the game, then
copy it over the installed plugin:

```
cp quicksilver.asi "<game>/bin/plugins/"
```

`include\` is a copy of the VISE SDK headers. `main_v*.cpp.bak` next to
`main.cpp` are the revision backups.

## What 6.8 does

The world's timescale is the game's own `SET_TIME_SCALE(0.05)`. Jason is pulled
back to real time piece by piece:

- **His dt.** The global dt / 1/dt reads inside his task FSM, motion update,
  ped group and per-entity updates return his real dt (`fsm`, `motion`,
  `dtwin`, `group`, `entity`).
- **His animation and collider.** His anim dt (`0x4EDEBB3`) and his collider
  physics dt are multiplied by 20, with the ground fix and ground stick that
  keep his long steps from launching him.
- **His clock.** Probe 6 showed his locomotion ramp is driven by the game clock
  in ms, not by a dt read. 5.4 makes the clock-delta to seconds constants in his
  own functions (`mssites.inc`, 10 sites) read the constant times his time
  scale while his object is in the compared register; elapsed game ms then
  becomes his real seconds. Stamps stay world-clock values.
- **His animation speed.** The anim context dt slot uses
  `1 + 0.2 x (speed - 1)`, while root motion divides by that same dt, so his
  distance covered still follows the movement speed.
- **His collisions.** Ragdoll, impact reactions and collision damage are off
  while slow-mo is on (`SET_PED_CAN_RAGDOLL`,
  `SET_RAGDOLL_BLOCKING_FLAGS`, `SET_ENTITY_PROOFS` bit 2). The blocking flags
  gate at `0x4626D50` is why a car hit used to play a fall animation instead of
  a ragdoll; the flags now stop the reaction at the source.

### 6.5 mass

His physics instance is `[ped+0x38]` -> level table -> inst, and the inst's
collider is `[inst+0x20]`. The collider stores mass / inverse mass as a float
pair at `+0x28` / `+0x2C` (97 kg and 1/97 for Jason; the game's own impulse code
divides by `+0x28` at `0x1AE09C2`).

While slow-mo is on, that pair is scaled by `massmul` every tick and restored
to its base when it ends. The collider is per-instance, so no other ped is touched,
and no force or impulse is written anywhere. A collider rebuilt during the
override is divided back to its base before it is scaled again, so a respawn
cannot leave Jason heavy after the slow-mo ends.

### 6.8 hand trail

`_START_PTFX_LOOPED_ON_ENTITY_BONE` and `REQUEST_NAMED_PTFX_ASSET` register with the
current script's handler (`0xA54D90` -> thread `+0x378`) without a null check; the thread
VISE ticks in has none, so they fault. The looped start itself is `0x2985040` (called by
the script resource constructor `0x29E84E0`); 6.8 calls it directly with his entity
(`0x350170` on the handle) and the hand bone index, sets the colour with
`SET_PARTICLE_FX_LOOPED_COLOUR`, and stops its own ids with `0x2985410` (the resource's
destroy). `sp_ent_electric_spark_trail` contains `sp_ent_electric_spark_trail_wide`,
which spawns 80-150 particles per metre moved (rate over distance, life 0.5-1.2 s of
world time). `ent_core` must already be resident.

### 6.9 colour and smoke points

Correction to the above: the effect is two events, `sp_ent_electric_spark_trail` (sparks,
156-226/s, life 0.1 s) and `sp_ent_electric_smoke_trail` (the ribbon); `_wide` belongs to
another effect. The looped tint multiplies the particle colours (orange `1, 0.49, 0.34`), so
6.9 drops it and writes sky blue `0.53, 0.81, 0.98` into the rgb of both `ptxu_Colour` rgba
keyframe props (hashes `0xE7851995`, `0xC1444D14`; alpha untouched) of both particle rules.
The rule comes from `0x18AC660(effect hash)`; layout is in the 6.9 comment in `main.cpp`.
The smoke emitter spawned 15/s falling to 0 per 0.25 s loop, under one point per real
second in slow-mo, hence the long straight "web" segments. Its empty spawn-over-distance
keyframe gets one entry of ours (`kFxSmokePerMetre` = 10), and its size scalar (0 -> 100 -> 0
per loop) is held at 100 so the added points have width. No time scale is touched.

The effect actually used is the copy in `ent_core_amb`, the first fxlist that has it. In game
6.9 turned the smoke (CPU-simulated `ptxtrail`) sky blue, but the sparks stayed orange.

### 6.10 GPU keyframe texture

`sp_ent_electric_spark_trail` is a GPU-simulated particle rule. The GPU samples a keyframe
texture baked into the asset and never reads the CPU keyframes 6.9 changed. The layout:

- Particle rule `+0x1B8` points to the texture object: `+0x18` data, `+0x38` u16 width (16),
  `+0x3A` u16 height. The format is RGBA16F with a row pitch of `0x100`.
- Rows 0-1 hold one texel per keyframe property, at a fixed slot. All 696 rules in
  `ent_core_amb` were checked: slot 14 is rgba `0xE7851995` and slot 15 is rgba `0xC1444D14`.
- A one-key property stores its value in the slot. A curve stores
  `(0xFFFF, 0xFFFF, -, (row + 0.5) / height)` and puts its 16 samples over life in that row.

For the sparks, slot 14 points at row 5, `(1, 0.486, 0.337, a)`, and slot 15 is white. 6.10
writes sky blue into the rgb of those texels, keeps alpha, and restores them with the
keyframes. larp watches guest memory writes (`GetWriteWatch`), so the change should reach
the GPU copy; this is unconfirmed until tested in game. The smoke rule has no texture
(`+0x1B8` = 0).

**Result:** this is a dead end. After load, the texture object's `+0x18` holds a handle
(`0x40000000_01000C04`, an index) instead of a pointer. The physical segment that held the
texels is zeroed, so only the GPU copy exists. The write faulted inside the patch `__try`,
which skipped the smoke part as well.

### 6.11 spark tint

ptxu_Colour vtable slot 5 (`0x55A43B0`) builds each emitter's colour in floats as
`rgb *= lerp(1, tint, w)`:

- `tint` is effect instance `+0x300`. `SET_PARTICLE_FX_LOOPED_COLOUR` stores it unclamped
  (`0x4E90470`, keeping w).
- `w` is the colour behaviour's `+0x1BC`: 1.0 on `spark_trail` and 0 on `smoke_trail`.

So the looped tint recolours only the sparks. In 6.8 a sky-blue tint just multiplied the
orange to `(0.53, 0.39, 0.33)`. 6.11 uses `tint = (sky / baked - 1) / w + 1` per channel,
with `baked` taken from the rule's CPU copy of the rgba keyframe before it is overwritten.
That gives `(0.53, 1.67, 2.91)`. It is set on each emitter start and logged in the recolour
line.

## Config

`bin\quicksilver.ini`, section `[quicksilver]` - all optional, these are the
defaults:

```
fsm=1        task tree dt window
sites=0      the 74 global dt reads (no effect in 4.0, off)
anim=1       his per-entity anim dt
phys=1       his collider physics dt
motion=1     his motion dt
dtwin=1      the dt stubs and windows
group=2      his ped group window
entity=1     his entity windows
contact=1    his collider contact steps
rot=-1       his turn rate (auto)
ab=0         A/B windows (physics / anim) for testing
probe=0      0 off, 6 = time source search (5.2)
ctx=1        his-context check on the dt stubs
ptrsites=1   pointer / wide reads of the timeset (5.0)
copysites=1  the timer copy block dt / 1/dt / seconds
animwin=1    anim phase window around his anim callbacks (5.0)
c3=1         his per-entity timestep comp3+0x54 (5.0)
clock=0      his own game clock (5.3; 5.4 replaced it, not recommended)
msdt=1       the clock-delta -> seconds constants in his functions (5.4)
runonly=1    no sprint in slow-mo (run and sprint are one speed)
groundfix=1  solver push-out / launch fixes for his long steps
stick=1      ground stick (no launching off small bumps)
mass=1       Jason's mass override while slow-mo is on (6.5)
massmul=1000 mass multiplier (97 kg -> ~97 t)
fx=1         sky blue electric trail on both hands and feet (6.8-6.12)
hud=1        on-screen speed readout
knock=1      touched peds go limp (6.13)
smash=1      break and launch objects ahead (6.14)
melee=1      strikes launch peds, vehicles and objects (6.17, 6.18)
log=0        write vise.log (0 = off, no log overhead)
```

There is no ini by default, so all of the above is what runs; create the file to
change a value. `log=0` keeps the log empty until you set it to 1. `probe=6` reruns the time-source search: hold forward from a
standstill, release at full speed, stand still and hold forward again until the
log says `DONE`. It writes `bin\quicksilver_probe.txt`. It does **not** reset
itself, so set `probe=0` (or delete the line) before the next launch.

## Reading the log

The log is off by default (`log=0`). Set `log=1` in `quicksilver.ini` to write it.

`<game>\bin\vise.log`

```
quicksilver: config ... mass 1 massmul 1000 fx 1
quicksilver: Jason mass 97.0 -> 97000 kg (x1000, collider ...) while slow-mo is on
quicksilver: hand trail - ent_core PTFX asset loaded
quicksilver: hand trail on - sp_ent_electric_spark_trail on both hands and feet (ids ...), sky blue
quicksilver diag: speed 7.21 | REAL 7.18 m/s | ... | mass 97000 kg | his time x20.0 ... | fx starts 4 ids ...
```

- The `Jason mass` line appears once per slow-mo, on the first tick. `97.0` is
  his normal mass and the second number is what the override wrote; the collider
  address is the one it was written to.
- `mass 97000 kg` in the diag line keeps confirming the override every second.
- `mass=0` turns the override off; `massmul` changes its strength. 1000 is
  roughly a loaded train car; a real tank is about 600.
- `hand trail - ent_core PTFX asset loaded` appears once per slow-mo. `NOT loaded`
  means the asset is not resident and there is no trail (it cannot be requested
  from the VISE tick).
- `fx starts` / `ids` in the diag line: emitters started so far and the live ids (0 = not running).

## Current state

6.18 (melee launch for vehicles and objects) is built and installed (`bin\plugins\quicksilver.asi`)
and is untested in game. 6.17 (melee launch on peds, working, ragdolls clamped at about 80 m/s) is kept as
`bin\plugins\quicksilver_v617_loaded.asi.bak`. 6.16 (D-pad Down speed reset, untested) is kept as `bin\plugins\quicksilver_v616_loaded.asi.bak`. 6.15 (ground stick at every speed, untested) is kept as
`bin\plugins\quicksilver_v615_loaded.asi.bak`. 6.14 (smash-through, seen working in the log: 155 smashed) is kept as
`bin\plugins\quicksilver_v614_loaded.asi.bak`. 6.13 (touch ragdoll, tested: works) is kept as `bin\quicksilver_v613_loaded.asi.bak`. 6.12 is kept as `bin\quicksilver_v612_loaded.asi.bak`, 6.11 as
`bin\quicksilver_v611_loaded.asi.bak`. 6.10 has been tested: the texture write faulted, the
sparks stayed orange, and the smoke lost its points. 6.11 (spark tint above 1) works: the
particle trail shows sky-blue sparks and smoke.
