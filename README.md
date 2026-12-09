# Obelisk Chamber

<a href="https://recomplauncher.com/game/obeliskchamber"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

**Fire Emblem: Fortune's Weave, rebuilt to run natively on your PC.**

Play at up to 120 fps, at any resolution and on any screen shape, with DLSS, FSR 3 or XeSS, HDR, mods, and keyboard and mouse or
any controller. This isn't an emulator: the game's own code is rebuilt into a real PC program, on your PC, from your own copy of
the game.

**[Download](https://github.com/xinthefreefallxai/ObeliskChamber/releases/latest)** ·
[What's new](https://github.com/xinthefreefallxai/ObeliskChamber/tree/master/docs/releases) ·
[Player guide](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/PLAYING.md)

> **Built on [fefw-recomp](https://github.com/Goldoire/fefw-recomp) by Goldoire,** who made this port. Most of the code here is
> still Goldoire's, and everything Obelisk Chamber adds stands on that work. Thank you, Goldoire.

## Features

### Smooth and sharp
- **60 or 120 fps**, at any resolution and render scale, with dynamic resolution if you want it.
- **DLSS, FSR 3 and XeSS** upscaling, and **DLSS or FSR 3 frame generation**.
- **HDR**, using the game's own HDR picture.
- **Graphics presets from Low to Ultra**, plus fine control over shadows, reflections, ambient occlusion, crowds and scenery, and
  the console's Docked or Handheld quality.
- **Shaders built ahead of time** and textures streamed in the background, for smooth play and short loads.

### Made for your screen
- **Ultrawide (21:9, 32:9 and wider):** a wider view of the world, with menus and the HUD centred and talk portraits widened to fit.
- Windowed, borderless or fullscreen.

### Play your way
- **Keyboard and mouse** through the game's own mouse controls (made for the Switch 2's mouse mode), with keys you can remap.
- **Any controller**, with button prompts that match the one in your hands, and DualSense haptics.
- **5.1 surround** or stereo, and volume up to 200%.
- Every language the game ships with, your DLC, and the game's photos saved to a folder.

### Settings and saves inside the game
- **Recomp Options** in the game's own **System** menu, styled like the game, or the **F1** overlay. Most settings change while
  you play.
- **Save slots:** keep several playthroughs side by side, name them, and save or load any slot in one press from the menu.

### Mods
- **A mod manager in the launcher:** install mods from a file or folder, set which one wins, switch parts on or off, and browse
  GameBanana if you turn it on.
- **A Mods menu on the title screen** to switch mods on and off in game.
- **Works with emulator mods:** RomFS mods in the usual folder layout, and `.ips` / `.pchtxt` code patches.
- **Code mods as DLLs**, which can add their own menus and panels in the game.

### A launcher that does the work
- **Point it at your dump and press Set up.** It checks your files, builds the game for your processor and prepares the shaders.
  Nothing else to install.
- **Updates itself,** keeping your saves, settings and mods.
- **Styled after the game's menus,** and fully usable with a controller.
- **Linux and Steam Deck** through Proton, with **Add to Steam** for Game Mode.

## Get started

**You need:**
- Windows 10 or 11 (64-bit), or Linux / Steam Deck
- An Intel Core i3 / i5 / i7 or AMD FX / Ryzen processor (2008 or newer), and a graphics card with Vulkan 1.3
- 16 GB of RAM and about 30 GB of free disk space
- Your own dump of the game at update **131072** (a folder or a `.nup` file)

**With RecompLauncher:** open [Obelisk Chamber on RecompLauncher](https://recomplauncher.com/game/obeliskchamber), install it,
pick your dump, and play. RecompLauncher builds the game for you the first time.

**From GitHub:**
1. Download the latest release's Windows `.zip` (or the Linux `.tar.gz`) from
   [Releases](https://github.com/xinthefreefallxai/ObeliskChamber/releases/latest) and extract it to its own folder.
2. Run `ObeliskChamber-launcher.exe` (on Linux, `ObeliskChamber-launcher.AppImage`).
3. On **Setup**, choose your dump and press **Set up**. The first build takes a while; you can pause it and carry on later.
4. Press **Play**.

DLSS, FSR 3 and XeSS need files from NVIDIA, AMD or Intel that we can't include. The
[player guide](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/PLAYING.md#upscalers) shows where to get them
and where they go.

> **No game files are included or downloadable here.** You need your own legally dumped copy of the game; everything that reads it
> happens on your PC. See [LEGAL.md](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/LEGAL.md). Not affiliated
> with or endorsed by Nintendo or Intelligent Systems.

## Help

The [player guide](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/PLAYING.md) covers settings, controls,
upscalers, mods and troubleshooting. Something wrong? Open an [issue](https://github.com/xinthefreefallxai/ObeliskChamber/issues)
with your `ObeliskChamber.log`, your graphics card and driver, and the release you used. Please don't attach game files.

## Credits

**[Goldoire](https://github.com/Goldoire)** made [fefw-recomp](https://github.com/Goldoire/fefw-recomp), the port this project is
built on. It brought the game to PC natively, with its frame rate, resolution, upscaling, ultrawide and control options and the
launcher that sets it all up. With the last release, Goldoire wrote that anyone is free to continue the work, and Obelisk Chamber
does that.

With thanks to fefw-recomp's contributors (Stellarznith, Aidan Kinzett, Paulius (Kompas9), Abubakar-ux and rushodian-jpg),
[Stephen Jayakar](https://github.com/stephenjayakar/fefw-recomp) and [Paulius](https://github.com/Kompas9/fefw-recomp), whose forks
brought speed-ups and fixes, ranbinrang-rgb, Mi-Kel and metrist38, and the many ports, mods and libraries this project learns from
and builds on. The full credits, licences and who wrote what are in
[CREDITS.md](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/CREDITS.md).

## For developers

[Building from source](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/BUILDING.md) ·
[Everything Obelisk Chamber changes, in detail](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/FEATURES.md) ·
[Every setting](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/runtime/docs/CONFIG.md) ·
[Testing](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/TESTING.md) ·
[Contributing](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/BUILDING.md#contributing)

## License

GPL-3.0 ([LICENSE](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/LICENSE)). Third-party code keeps its own licence.
