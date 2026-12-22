<div align="center">

<h1>QuicksilverVI</h1>

<p><strong>Quicksilver Powers for GTA VI 1.0.2.1</strong></p>

![Current version](https://img.shields.io/badge/current%20version-0.3.0-ec4899?style=flat-square)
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

**QuicksilverVI** is a VISE plugin for **GTA VI 1.0.2.1**. It gives powers to Jason by slowing time to **0.05x** while he keeps his real-time movement, animation and physics. Optional abilities add heavy mass, a sky-blue trail, touch ragdoll, smash-through, melee launches, a speed shock wave and window smashing.


## Features

- **Slow motion.** The world runs at `0.05x` by default. Jason moves, animates and collides at real time.
- **Speed control.** T / G / Y or D-pad change Jason's speed in 0.5x steps. D-pad Down resets it to 1x.
- **World speed.** `[` and `]` change the world speed from `0.01x` to `1.0x` while slow motion is on. On gamepad, hold RB and press D-pad Left / Right.
- **New movement and physics.** The plugin controls Jason's velocity itself: WASD, the arrow keys or the left stick move him, relative to the camera. On keyboard, hold Shift to jog and tap Shift to sprint. On gamepad, run works as in the game: in classic controls, hold A to jog and tap A to sprint; in modern controls, hold L3 with the stick fully pushed to sprint and push the stick halfway to jog. Space / X jumps at real time. Jumps, falls, inclines and stairs work like normal play. Cars and props no longer launch or teleport Jason.
- **Abilities toggle.** Numpad 5 / RS turns the abilities off and on: mass, touch ragdoll, smash, push and window smash. Slow motion stays on. The HUD shows abilities on or off.
- **Mass.** Jason's mass is multiplied by 1000 while slow motion is on, so his body knocks peds and props aside.
- **Electric trail.** Sky-blue sparks and smoke follow both hands and both feet.
- **Touch push.** Cars, peds and props Jason runs into get his exact speed. A stopped car leaves at 500 m/s when he runs 500 m/s. Cars are pushed in one hit and crumple.
- **Smash.** He breaks and launches loose props ahead of him.
- **Melee launch.** His punches and kicks send peds, vehicles and objects flying. Punch speed follows his speed multiplier: the faster he moves, the faster he punches.
- **Window smash.** At over 300 m/s, cars Jason passes within 2 meters have their windows blown out, without contact.
- **Water walking.** While slow motion is on, Jason runs on water instead of sinking. His speed is capped at 20x on the water, and the plugin builds the floor only over water.
- **Minigames and interactions.** Minigames (snapgun, safes, car key cloning and others) and interactions (prompts, hold-to-press, keypads and others) run at Jason's time in slow motion.
- **HUD.** The readout shows the world speed, Jason's speed multiplier, his speed in m/s and abilities on or off.
- **Config.** Ability settings and key bindings are in `quicksilver.ini`.

## Controls

| Action | Keyboard | Gamepad |
| :--- | :--- | :--- |
| Toggle slow motion | **E** | Hold **A**, tap **D-pad Left** |
| Raise Jason's speed | **T** | **D-pad Right** (0.5x steps) |
| Lower Jason's speed | **G** | **D-pad Left** |
| Reset Jason's speed | **Y** | **D-pad Down** |
| Toggle abilities | **Numpad 5** | **RS** |
| Lower world speed | `[` | Hold **RB**, press **D-pad Left** |
| Raise world speed | `]` | Hold **RB**, press **D-pad Right** |
| Move | **W A S D** or arrow keys | **Left stick** |
| Jump | **Space** | **X** |
| Jog / sprint | Hold **Shift** = jog, tap **Shift** = sprint | Classic: hold **A** = jog, tap **A** = sprint. Modern: hold **L3** + full stick = sprint, half stick = jog |

The speed keys work only while slow motion is on. The abilities toggle works at any time. The keyboard and gamepad bindings are customizable in `quicksilver.ini`. The mod reads the keyboard directly from Windows, with `GetAsyncKeyState` and a low-level keyboard hook. The runner does not need to pass these keys to the game. Custom gamepad bindings apply only when XInput is available. If a game action uses the same key, change it in the ini.

The movement controls (WASD, arrows, left stick, Shift, Space / X) are fixed. Gamepad running uses the game's own on-foot controls: A in classic controls, L3 and the left stick in modern controls.


## Install

Quicksilver is a VISE plugin. **Install VISE for your runner first.** This repo does not include the VISE runtime.

1. Download the latest release zip from [Releases](https://github.com/ApolloVulpez/QuicksilverVI/releases/latest). The zip holds `plugins\quicksilver.asi` and `quicksilver.ini`.
2. Put `plugins\quicksilver.asi` in the VISE `plugins` folder next to your runner `.exe` (for example, `CNF-Larp-AMD\bin\plugins\quicksilver.asi`).
3. Optional: copy `quicksilver.ini` to the folder above `plugins\` (usually `bin\`, next to `vise.ini`). The plugin reads the file from there. With no file, the defaults run.
4. Launch the game. VISE's `vise.log` should list `quicksilver.asi` under loaded plugins.

### Updating

1. Close the game.
2. Download the new release zip from [Releases](https://github.com/ApolloVulpez/QuicksilverVI/releases/latest).
3. Replace `plugins\quicksilver.asi` with the new build.
4. Keep your `quicksilver.ini`. The update does not touch it.
5. Launch the game. The plugin has no other files.

## Configuration

All settings are in the `[quicksilver]` section of `quicksilver.ini`.

### Abilities

| Setting | Default | Action |
| :--- | :--- | :--- |
| `ExtremeMass` | `true` | Make Jason and Lucia have more mass when time is slowed |
| `MassMultiplier` | `1000` | How much heavier they are while slow motion is on |
| `ElectricTrail` | `true` | Sky-blue electric trail on both hands and feet while slow motion is on |
| `ShowHud` | `true` | Show the HUD while slow motion is on |
| `Knockback` | `true` | Peds Jason touches go limp; cars, peds and props he runs into take his speed; windows smash over 300 m/s |
| `PunchKickCars` | `true` | While slow motion is on, punches and kicks send cars and loose objects flying |
| `PunchKickPeds` | `true` | While slow motion is on, punches and kicks send pedestrians flying |
| `WaterWalk` | `true` | Run on water while slow motion is on |

### Keyboard

| Setting | Default | Action |
| :--- | :--- | :--- |
| `ActivateKey` | `E` | Turn slow motion on or off |
| `SpeedUpKey` | `T` | Raise the speed by 0.5x while slow motion is on |
| `SpeedDownKey` | `G` | Lower the speed by 0.5x while slow motion is on |
| `SpeedResetKey` | `Y` | Reset the speed to 1x while slow motion is on |
| `AbilitiesKey` | `Numpad5` | Turn abilities (mass, touch ragdoll, smash, push, window smash) off or on |
| `WorldDownKey` | `[` | Lower the world speed while slow motion is on |
| `WorldUpKey` | `]` | Raise the world speed while slow motion is on |

Use one letter or number, `F1` to `F24`, `Numpad0` to `Numpad9`, an arrow key, or a named key such as `Space`, `Enter`, `Esc`, `Tab`, `Shift`, `Ctrl` or `Alt`.

### Gamepad

| Setting | Default | Action |
| :--- | :--- | :--- |
| `ActivateButton` | `A` | Button to hold for the activation chord |
| `ActivateTapButton` | `DpadLeft` | Button to tap while `ActivateButton` is held |
| `SpeedUpButton` | `DpadRight` | Raise the speed by 0.5x while slow motion is on |
| `SpeedDownButton` | `DpadLeft` | Lower the speed by 0.5x while slow motion is on |
| `SpeedResetButton` | `DpadDown` | Reset the speed to 1x while slow motion is on |
| `AbilitiesButton` | `RS` | Button to turn abilities off or on |
| `WorldModifierButton` | `RB` | Hold to use D-pad Left / Right for world speed |

Use `A`, `B`, `X`, `Y`, `LB`, `RB`, `Back`, `Start`, `DpadLeft`, `DpadRight`, `DpadUp`, `DpadDown`, `LS` or `RS`. The other settings are in the same file. Every key is optional. Custom gamepad bindings apply only when XInput is available.

## License

QuicksilverVI is closed source. Copyright (c) 2026 ApolloVulpez. All rights reserved.

The source code is not published. You may download and use the official release packages for personal, non-commercial use, However you may use it any form of video/media with no restrictions. You may not copy, modify, republish or redistribute the mod without written permission. See [LICENSE](LICENSE) for the full terms.

## Dependency: VISE

Quicksilver is a plugin for **VISE (VI Script Extender)**, the open-source mod loader and scripting framework for GTA VI `1.0.2.1`. VISE provides the plugin loader, the tick callback, the native invoker and the log.

- **Required:** install VISE for your runner before you install Quicksilver. VISE is not included in this repo.
- **VISE source:** <https://github.com/letilav0/VISE>
- **VISE releases:** <https://github.com/letilav0/VISE/releases>
- **API:** the plugin uses the VISE host API v1 (`vise_host_api_v1`, ABI 1.x).
- **License:** VISE and its SDK are MIT licensed. VISE is not part of the QuicksilverVI release files.
- **Game build:** the plugin uses RVAs for GTA VI `1.0.2.1`. Other game builds are not supported.
