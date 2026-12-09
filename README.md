<div align="center">

<h1>QuicksilverVI</h1>

<p><strong>Quicksilver Powers for GTA VI 1.0.2.1</strong></p>

![Current version](https://img.shields.io/badge/current%20version-0.1.0-ec4899?style=flat-square)
[![Downloads](https://img.shields.io/badge/downloads-0-10b981?style=flat-square)](https://github.com/ApolloVulpez/QuicksilverVI/releases)
[![License](https://img.shields.io/badge/license-All%20Rights%20Reserved-ef4444?style=flat-square)](#license)

[![Game version](https://img.shields.io/badge/game-1.0.2.1-f59e0b?style=flat-square)](#compatibility)
[![Emulators](https://img.shields.io/badge/emulators-CNF--Larp%20%C2%B7%20LARPSLOP%20%C2%B7%20ReVIctory%20%C2%B7%20Vesper%20%C2%B7%20xmem-6366f1?style=flat-square)](#compatibility)

[Features](#features) &nbsp;&middot;&nbsp;
[Controls](#controls) &nbsp;&middot;&nbsp;
[Install](#install) &nbsp;&middot;&nbsp;
[Build](#building-from-source) &nbsp;&middot;&nbsp;
[VISE](#dependency-vise)

</div>

---

**QuicksilverVI** is a VISE plugin for **GTA VI 1.0.2.1**. It slows the world to **0.05x** while Jason keeps his real-time movement, animation and physics. Optional abilities add heavy mass, a sky-blue trail, touch ragdoll, smash-through and melee launches.

## Compatibility

| Target | Level |
| :--- | :--- |
| GTA VI `1.0.2.1` | Full |
| CNF-Larp / Larp | Full |
| LARPSLOP | Full |
| ReVIctory | Full |
| Vesper | Full |
| xmem | Full |

The game build is fixed: the plugin uses RVAs for `1.0.2.1`. Other game builds are not supported. `xmem` uses the Windows `.asi` through Wine/Proton; this repo does not include a native Linux `.so` build.

## Features

- **Slow motion.** The world runs at `0.05x`. Jason moves, animates and collides at real time.
- **Speed control.** D-pad Right / Left changes Jason's speed in 0.5x steps. D-pad Down resets it to 1x.
- **Mass.** Jason's mass is multiplied by 1000 while slow motion is on, so his body knocks peds and props aside.
- **Electric trail.** Sky-blue sparks and smoke follow both hands and both feet.
- **Touch ragdoll.** Peds Jason touches go limp.
- **Smash.** He breaks and launches loose props ahead of him.
- **Melee launch.** His punches and kicks send peds, vehicles and objects flying.
- **HUD.** The on-screen readout shows his speed.
- **Config.** Every ability can be turned off in `quicksilver.ini`. Logging is off by default.

## Controls

| Action | Input |
| :--- | :--- |
| Toggle slow motion | Hold **A**, tap **D-pad Left**. If XInput is missing, **A + RB** |
| Raise Jason's speed | **D-pad Right** (0.5x steps) |
| Lower Jason's speed | **D-pad Left** |
| Reset Jason's speed | **D-pad Down** |

The plugin reads the Xbox controller through XInput. Without XInput it falls back to the game's own A and RB controls.

## Install

Quicksilver is a VISE plugin. **Install VISE for your runner first.** This repo does not include the VISE runtime.

1. Download the current build: [`quicksilver.asi`](quicksilver.asi).
2. Put it in the VISE `plugins` folder next to your runner `.exe`:

| Runner | Plugins folder |
| :--- | :--- |
| CNF-Larp / Larp | `Larp\bin\plugins\` |
| LARPSLOP | `LARPSLOP\plugins\` |
| ReVIctory | `plugins\` next to `victory.exe` |
| Vesper | `vesper\plugins\` |
| xmem | `plugins\` next to the runner (Wine/Proton) |

If your runner uses a different root, the rule is the same: `plugins\` next to the runner's `.exe`.

3. Optional: copy `quicksilver.ini.example` to `quicksilver.ini` in the folder above `plugins\` (usually `bin\`, next to `vise.ini`). The plugin reads the file from there. With no file, the defaults run.
4. Launch the game. VISE's `vise.log` should list `quicksilver.asi` under loaded plugins. With `log=1`, the plugin also writes `Quicksilver 0.1.0: loaded`.

### Updating

1. Close the game.
2. Replace `plugins\quicksilver.asi` with the new build.
3. Keep your `quicksilver.ini`. The update does not touch it.
4. Launch the game. The plugin has no other files.

Keep a copy of the old `.asi` if you want to roll back.

## Configuration

Copy `quicksilver.ini.example` to `quicksilver.ini` and edit the keys you need. The common toggles:

| Key | Default | Effect |
| :--- | :--- | :--- |
| `mass` | `1` | 1000x mass while slow motion is on |
| `massmul` | `1000` | Mass multiplier |
| `fx` | `1` | Hand and feet trail |
| `hud` | `1` | Speed readout |
| `knock` | `1` | Touch ragdoll |
| `smash` | `1` | Break and launch props |
| `melee` | `1` | Melee launch |
| `log` | `0` | Write `vise.log` |

The core timing keys (`fsm`, `sites`, `anim`, `phys`, `motion`, `dtwin`, `group`, `entity`, `contact`, `rot`, `ctx`, `ptrsites`, `copysites`, `animwin`, `c3`, `clock`, `msdt`, `runonly`, `groundfix`, `stick`) are listed in `quicksilver.ini.example`. Leave them at their defaults unless you are debugging.

## Building from source

### Requirements

- Windows 10 or 11, x64.
- Visual Studio 2022 with the **Desktop development with C++** workload (MSVC v143 and the Windows 10/11 SDK).
- No CMake. No package manager. No external libraries.

### Build

1. Clone or download this repo.
2. Run `build.bat` in the repo root.
3. The script finds Visual Studio with `vswhere`, loads `vcvars64.bat`, and compiles `main.cpp` with `/std:c++20 /O2 /MT /LD`. The output is `quicksilver.asi`; object files go to `obj\`.
4. Copy `quicksilver.asi` to your runner's `plugins\` folder.

If the build fails, the script prints `BUILD_EXIT=1` and the reason: no `vswhere`, no Visual Studio C++ tools, `vcvars64` failed, or the compiler failed.

The `include\` folder is a copy of the VISE SDK headers. The plugin includes `vise_game.hpp` and checks the VISE host ABI at load. If you build against a different VISE version, replace `include\` with that version's SDK headers and rebuild.

## Dependency: VISE

Quicksilver is a plugin for **VISE (VI Script Extender)**, the open-source mod loader and scripting framework for GTA VI `1.0.2.1`. VISE provides the plugin loader, the tick callback, the native invoker and the log.

- **Required:** install VISE for your runner before you install Quicksilver. VISE is not included in this repo.
- **VISE source:** <https://github.com/letilav0/VISE>
- **VISE releases:** <https://github.com/letilav0/VISE/releases>
- **API:** the plugin uses the VISE host API v1 (`vise_host_api_v1`, ABI 1.x) and the headers in `include\`.
- **License:** VISE and its SDK headers are MIT.
- **Game build:** the plugin uses RVAs for GTA VI `1.0.2.1`. Other game builds are not supported.

## License

QuicksilverVI is private software. **All rights reserved.** No license is granted for redistribution.

The VISE SDK headers in `include\` are MIT-licensed. See the VISE repository for their license.
