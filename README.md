# Skill Video Device Cache: Dragon's Dogma 2 skill menu freeze fix

A small [REFramework](https://github.com/praydog/REFramework) plugin that removes the 1-4 second freezes when you move
through skills in the vocation menu. The preview clips keep playing.

Made by Claude (Claude Opus 5.5, by Anthropic). Tested in game by Rajat. MIT license.

## What was wrong

Every time you highlight a skill, the game plays a small video clip. For each clip it:

1. creates a new Direct3D 11 device,
2. decodes the clip on the graphics card,
3. copies every frame back from the graphics card to normal memory.

With the AMD drivers this was seen on, steps like 3 (and closing the decoder) sometimes sit and wait for seconds, and the
game waits with them.

The plugin has the game decode these small clips (624x352) on the CPU, which takes about 1 ms of CPU time per frame, so there
is no graphics card copy to wait for. It also reuses one Direct3D 11 device instead of making a new one per clip.

## Install

You need REFramework for Dragon's Dogma 2. Download `SkillVideoDeviceCache-0.3.1-Fluffy.zip` from the
[Releases page](https://github.com/sirkanungorajat/DD2-in-game-vocation-long-stutter-fix/releases/latest). The same zip works for
Fluffy Mod Manager, Vortex and installing by hand. Turn off any older version of this mod first.

- **Fluffy Mod Manager:** add the zip and enable it.
- **Vortex:** install the zip and deploy. Vortex's Dragon's Dogma 2 support hands mods like this one to Fluffy Mod Manager,
  so then enable it in Fluffy too.
- **By hand:** open the zip and copy its `reframework` folder into the game folder. You can skip `modinfo.ini`.

**Uninstall:** disable the mod in your mod manager, or delete the `SkillVideoDeviceCache` files from `reframework/plugins`.

## Settings

`reframework/plugins/SkillVideoDeviceCache.ini`. Restart the game after a change.

| Option | Default | Meaning |
| --- | --- | --- |
| `enabled` | `1` | `0` turns the plugin off |
| `cpu_decode` | `1` | Decode the game's small clips on the CPU. This is the main fix |
| `cpu_max_height` | `720` | Only videos up to this many lines go to the CPU. Story movies (1080p and 4K) are bigger, so they still decode on the graphics card |
| `game_calls` | `1` | Reuse one Direct3D 11 device for the videos the game opens |
| `mode` | `cache` | `software` gives Media Foundation no Direct3D 11 device. Only for troubleshooting |
| `prewarm`, `prewarm_delay_ms` | `1`, `15000` | Create the reusable devices shortly after the game starts |
| `log` | `1` | Write `SkillVideoDeviceCache.log`. Started over at each game start, at most 1 MB |

## Compatibility

- **Game files:** none are changed. The plugin only redirects two video functions in memory, for calls made by the game itself
  and by Windows Media Foundation. The game's Direct3D 12 rendering and other mods are not touched.
- **Other mods:** used in game together with OptiScaler, SCSKiller, DD2 Pak Bridge and many REFramework script mods.
- **Driver updates:** nothing depends on a driver version, a driver file name or a graphics card brand. If the graphics
  device is lost or reset, the plugin drops it and makes a new one.
- **Game updates:** no game addresses are used. If an update changes how the game opens videos, the plugin does nothing for
  them and says so in the log.

## Testing and known limits

- Confirmed in game (vocation skill menu) with **version 0.3.1** on a Radeon RX 9070 XT with Adrenalin 26.12.1, alongside
  OptiScaler and SCSKiller. The automated tests in `tests/` also ran outside the game.
- **Not tested on NVIDIA or Intel hardware.** The CPU decoding does not involve the graphics card, so it should work there
  too, and it was tested on Microsoft's software graphics adapter. It is not known whether the freeze happens on those cards
  at all. If you have no freezes, you don't need this mod.
- Only videos opened through Windows Media Foundation are affected. Other causes of stutter are not.
- The reusable Direct3D 11 devices stay in memory while the game runs.

If something looks wrong, set `enabled=0` and check whether it goes away, then open an issue with your log file.

## Build

In the repository folder:

```
pip install ziglang
python build.py
```

The DLL lands in `build/` and the mod zip in `dist/`. `python build.py --tests` also builds the test program. `tests/runtests.ps1`
runs it with your own H.264 .mp4 files. No game files are included here.
