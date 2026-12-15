<div align="center">

<h1>QuicksilverVI</h1>

<p><strong>Quicksilver Powers for GTA VI 1.0.2.1</strong></p>

![Current version](https://img.shields.io/badge/current%20version-0.2.0-ec4899?style=flat-square)
![Downloads](https://img.shields.io/github/downloads/ApolloVulpez/QuicksilverVI/total?label=downloads&color=brightgreen)
[![License](https://img.shields.io/badge/license-all%20rights%20reserved-ef4444?style=flat-square)](#license)
[![Game version](https://img.shields.io/badge/xbox-1.0.2.1-f59e0b?style=flat-square)](#compatibility)
[![Emulators](https://img.shields.io/badge/emulators-CNF--Larp%20%C2%B7%20LARPSLOP%20%C2%B7%20ReVIctory%20%C2%B7%20Vesper%20%C2%B7%20xmem-6366f1?style=flat-square)](#compatibility)

[Features](#features) &nbsp;&middot;&nbsp;
[Controls](#controls) &nbsp;&middot;&nbsp;
[Install](#install) &nbsp;&middot;&nbsp;
[Configuration](#configuration) &nbsp;&middot;&nbsp;
[VISE](#dependency-vise) &nbsp;&middot;&nbsp;
[License](#license) &nbsp;&middot;&nbsp;
[Buy me a coffee](https://ko-fi.com/apollovulpez)

</div>

---

**QuicksilverVI** is a VISE plugin for **GTA VI 1.0.2.1**. It gives powers to Jason and Lucia by slowing time to **0.05x** while they keep their real-time movement, animation and physics. Optional abilities add heavy mass, a sky-blue trail, touch ragdoll, smash-through and melee launches.


## Features

- **Slow motion.** The world runs at `0.05x`. Jason moves, animates and collides at real time.
- **Speed control.** D-pad Left / Right changes Jason's speed in 0.5x steps. D-pad Down resets it to 1x.
- **Mass.** Jason's mass is multiplied by 1000 while slow motion is on, so his body knocks peds and props aside.
- **Electric trail.** Sky-blue sparks and smoke follow both hands and both feet.
- **Touch ragdoll.** Peds Jason touches go limp.
- **Smash.** He breaks and launches loose props ahead of him.
- **Melee launch.** His punches and kicks send peds, vehicles and objects flying.
- **Water walking.** While slow motion is on, Jason runs on water instead of sinking. His speed is capped at 20x on the water, and the plugin builds the floor only over water.
- **HUD.** The on-screen readout shows his speed.
- **Config.** Every ability can be turned off in `quicksilver.ini`. Logging is off by default.

## Controls

| Action | Keyboard | Gamepad |
| :--- | :--- | :--- |
| Toggle slow motion | **E** | Hold **A**, tap **D-pad Left** |
| Raise Jason's speed | **T** | **D-pad Right** (0.5x steps) |
| Lower Jason's speed | **G** | **D-pad Left** |
| Reset Jason's speed | **Y** | **D-pad Down** |

The speed keys work only while slow motion is on. The keyboard and gamepad controls are customizable in `quicksilver.ini`. The mod reads the keyboard directly from Windows, with `GetAsyncKeyState` and a low-level keyboard hook. The runner does not need to pass these keys to the game. Custom gamepad bindings apply only when XInput is available. If a key still does nothing, add `Logging = true` under `[quicksilver]` in `quicksilver.ini`, restart the game, press the key, and look for `quicksilver: keyboard hook installed` and `quicksilver: keyboard raw ...` in `vise.log`. The release `quicksilver.ini` has no `Logging` key, so logging is off by default. Set the line to `false` or remove it when the keys work. If a game action uses the same key, change it in the ini.


## Install

Quicksilver is a VISE plugin. **Install VISE for your runner first.** This repo does not include the VISE runtime.

1. Download the latest release zip from [Releases](https://github.com/ApolloVulpez/QuicksilverVI/releases/latest). The zip holds `plugins\quicksilver.asi` and `quicksilver.ini`.
2. Put `plugins\quicksilver.asi` in the VISE `plugins` folder next to your runner `.exe` (for example, `CNF-Larp-AMD\bin\plugins\quicksilver.asi`).
3. Optional: copy `quicksilver.ini` to the folder above `plugins\` (usually `bin\`, next to `vise.ini`). The plugin reads the file from there. With no file, the defaults run.
4. Launch the game. VISE's `vise.log` should list `quicksilver.asi` under loaded plugins. With `Logging = true` added to the ini, the plugin also writes `Quicksilver 0.2.0: loaded`.

### Updating

1. Close the game.
2. Download the new release zip from [Releases](https://github.com/ApolloVulpez/QuicksilverVI/releases/latest).
3. Replace `plugins\quicksilver.asi` with the new build.
4. Keep your `quicksilver.ini`. The update does not touch it.
5. Launch the game. The plugin has no other files.

## Configuration

The controls are set in the `[quicksilver]` section of `quicksilver.ini`. Set `WaterWalk = false` there to turn water walking off while slow motion runs.

### Keyboard

| Setting | Default | Action |
| :--- | :--- | :--- |
| `ActivateKey` | `E` | Turn slow motion on or off |
| `SpeedUpKey` | `T` | Raise the speed by 0.5x while slow motion is on |
| `SpeedDownKey` | `G` | Lower the speed by 0.5x while slow motion is on |
| `SpeedResetKey` | `Y` | Reset the speed to 1x while slow motion is on |

Use one letter or number, `F1` to `F24`, an arrow key, or a named key such as `Space`, `Enter`, `Esc`, `Tab`, `Shift`, `Ctrl` or `Alt`.

### Gamepad

| Setting | Default | Action |
| :--- | :--- | :--- |
| `ActivateButton` | `A` | Button to hold for the activation chord |
| `ActivateTapButton` | `DpadLeft` | Button to tap while `ActivateButton` is held |
| `SpeedUpButton` | `DpadRight` | Raise the speed by 0.5x while slow motion is on |
| `SpeedDownButton` | `DpadLeft` | Lower the speed by 0.5x while slow motion is on |
| `SpeedResetButton` | `DpadDown` | Reset the speed to 1x while slow motion is on |

Use `A`, `B`, `X`, `Y`, `LB`, `RB`, `Back`, `Start`, `DpadLeft`, `DpadRight`, `DpadUp`, `DpadDown`, `LS` or `RS`. The other settings are in the same file. Every key is optional. Custom gamepad bindings apply only when XInput is available.

## License

QuicksilverVI is closed source. Copyright (c) 2026 ApolloVulpez. All rights reserved.

The source code is not published. You may download and use the official release packages for personal, non-commercial use. You may not copy, modify, republish or redistribute the mod without written permission. See [LICENSE](LICENSE) for the full terms.

## Dependency: VISE

Quicksilver is a plugin for **VISE (VI Script Extender)**, the open-source mod loader and scripting framework for GTA VI `1.0.2.1`. VISE provides the plugin loader, the tick callback, the native invoker and the log.

- **Required:** install VISE for your runner before you install Quicksilver. VISE is not included in this repo.
- **VISE source:** <https://github.com/letilav0/VISE>
- **VISE releases:** <https://github.com/letilav0/VISE/releases>
- **API:** the plugin uses the VISE host API v1 (`vise_host_api_v1`, ABI 1.x).
- **License:** VISE and its SDK are MIT licensed. VISE is not part of the QuicksilverVI release files.
- **Game build:** the plugin uses RVAs for GTA VI `1.0.2.1`. Other game builds are not supported.
