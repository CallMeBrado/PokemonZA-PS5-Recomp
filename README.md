<div align="center">

<img src="docs/images/banner.jpg" alt="A street in Lumiose City with a person kneeling by a Skiddo and a Dedenne nearby" width="100%">

# Pokémon Legends: Z-A on PS5

**Explore Lumiose City, catch Pokémon and battle in real time in this native PS5 port of the Nintendo Switch 2 Edition.**

![Platform](https://img.shields.io/badge/platform-PS5%20homebrew-0070D1?style=for-the-badge&logo=playstation&logoColor=white)
[![Release](https://img.shields.io/github/v/release/CallMeBrado/PokemonZA-PS5-Recomp?style=for-the-badge&color=FFC933&label=release)](https://github.com/CallMeBrado/PokemonZA-PS5-Recomp/releases/latest)
![Frame rate](https://img.shields.io/badge/up%20to-120%20fps-7B4DFF?style=for-the-badge)
![Resolution](https://img.shields.io/badge/up%20to-1440p-3EC98A?style=for-the-badge)

[![Support me on Ko-fi](https://img.shields.io/badge/Ko--fi-support%20me-FF5E5B?style=for-the-badge&logo=kofi&logoColor=white)](https://ko-fi.com/callmebrado)
[![Buy me a coffee](https://img.shields.io/badge/Buy%20me%20a%20coffee-support%20me-FFDD00?style=for-the-badge&logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/callmebrado)

[**Download**](https://github.com/CallMeBrado/PokemonZA-PS5-Recomp/releases/latest) · [Features](#features) · [What works](#what-works) · [Install](#install) · [First launch](#first-launch) · [Picture choices](#picture-choices) · [PS5 settings](#ps5-settings) · [Help](#help) · [Support](#support)

</div>

---

## Features

- 🎮 **Its own app** with an icon and launch art. The game's code runs natively on the PS5, without an emulator.
- ⚡ **60 fps in most places.** On a 120 Hz TV you can turn off the cap or show up to 120 fps with frame generation.
- 🖼️ **A sharper picture.** Render at up to 1440p and upscale with FSR 1.
- 🔘 **PlayStation button prompts** in menus and texts, or Nintendo or Xbox ones. Confirm with Circle or Cross.
- 📳 **DualSense vibration.**
- 💾 **A save for each PS5 profile,** backed up while you play. You can also bring your save from Mariachii or ProsperoEden.
- 💻 **Easy setup.** Send your game from a computer's browser.

> [!NOTE]
> The game isn't included. You need your own dump of the **Nintendo Switch 2 Edition, update 393216**. On the first launch you send it to the PS5 from a computer's browser.

## What works

This is the first release, tested on one PS5.

| | |
| --- | --- |
| **Works** | The main story up to Rank V and the battle with Rogue Mega Absol, where the mission "The Secrets of Mega Evolution" begins |
| **Not tested yet** | The story after that, the Mega Dimension DLC and online play |
| **Doesn't work** | The original Switch version of the game |
| **Known issues** | Short stutters the first time something new appears. Busy places can drop to around 48 fps for a moment. No sound from the controller's speaker and no light bar colors |

## Screenshots

Captured on PS5. The two setup pictures are the port's own screens with an example address. Select a picture to see it at full size.

| Title screen | Lumiose City |
| :---: | :---: |
| [<img src="docs/images/title-screen.jpg" alt="Title screen with a Circle button prompt">](docs/images/title-screen.jpg) | [<img src="docs/images/lumiose-city.jpg" alt="Looking down a sunny street toward Prism Tower">](docs/images/lumiose-city.jpg) |
| **Choose your partner** | **The city at night** |
| [<img src="docs/images/starters.jpg" alt="Taunie with Totodile, Tepig and Chikorita">](docs/images/starters.jpg) | [<img src="docs/images/park-at-night.jpg" alt="Walking through a park at night with the city behind it">](docs/images/park-at-night.jpg) |
| **Setup on the TV** | **Send your files from a browser** |
| [<img src="docs/images/setup-screen.png" alt="Setup screen with the address to open and the progress of the upload">](docs/images/setup-screen.png) | [<img src="docs/images/setup-page.png" alt="Browser page for sending the game files and DLC">](docs/images/setup-page.png) |

## What you need

| | |
| --- | --- |
| **PS5** | Jailbroken, with [ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) and an ELF loader on port 9021 (such as etaHEN or elfldr) running |
| **Game** | Your own decrypted dump of the Switch 2 Edition, update 393216: an uncompressed `.nup` package, or the `exefs` and `romfs` folders |
| **Computer** | A browser on the same network as the PS5, to send the game once |
| **Space** | About 0.7 GB for the app and 6 GB for the game files |
| **TV** | 120 Hz for more than 60 fps |

## Install

The download has the port and the game's code translated for the PS5, but none of the game's own files. You need a computer with an FTP program, such as [FileZilla](https://filezilla-project.org), and an FTP server running on the PS5.

1. Download `PPSA94013-<version>.zip` from the [latest release](https://github.com/CallMeBrado/PokemonZA-PS5-Recomp/releases/latest) and unzip it. You get a folder named `PPSA94013`.
2. Connect the FTP program to your PS5's address. The port is usually `2121`.
3. Copy the whole `PPSA94013` folder into `/data/homebrew/`, so that this file exists:

   ```text
   /data/homebrew/PPSA94013/eboot.bin
   ```

4. Run ShadowMountPlus and wait until the game is on the home screen.
5. Open it and follow [First launch](#first-launch).

### Update

> [!IMPORTANT]
> Save, close the game and **keep `/data/pokemon-za/` as it is**. It holds your saves and settings, and the game files you sent from the browser.

Copy the new `PPSA94013` folder over the old one and choose to overwrite. **Don't delete the old folder first:** game files you copied by FTP are in it, and so are your saves if you moved the [data folder](#saves-and-backups) there.

## First launch

1. **Open the address.** The TV shows one like `http://192.168.1.20:8080`. Open it in a browser on a computer on the same network.
2. **Send your game.** Drop your `.nup` on the page, or the folder that holds `exefs` and `romfs`. Your whole dump folder works too: only those two are sent.
3. **Bring a save, if you like.** Drop the file named `main` from it on the same page.
4. **Choose Restart game** on the TV with Cross or Circle. The first start can stay black for a few seconds.

If the transfer stops, send the same files again. The ones the PS5 already has are skipped. To open this screen again later, choose **Port settings → Game → Game files**.

If you have a Z-A save in Mariachii or ProsperoEden on the same PS5, the setup screen offers to copy it. Press **Triangle**.

<details>
<summary><b>Copy the game files by FTP instead</b></summary>

Copy the `exefs` and `romfs` folders of your dump into `/data/homebrew/PPSA94013/game/`, so that this file exists:

```text
/data/homebrew/PPSA94013/game/exefs/main
```

A dump usually has both folders in `updates/393216`. The game checks the version when it starts.

</details>

## Picture choices

Change these in **Port settings → Graphics**. A new render resolution applies at the next start.

| What you want | Render resolution | Frame rate cap | Frame generation | What you get |
| --- | --- | --- | --- | --- |
| **The default** | 1080p | 60 fps | Off | 60 fps at the game's own size |
| **Smoothest** | 1080p | 60 fps | MihawkGen or Lossless | 120 fps on a 120 Hz TV: 60 real, 60 generated |
| **Sharpest** | 1440p | 60 fps | Off | 60 fps in the streets and scenes that were tested. Experimental |
| **The original pace** | 1080p | 30 fps | Off | 30 fps, as the game's own timing expects |

**Frame generation** needs the FSR 1 upscaler and a TV at least twice as fast as the cap. You can also render at 720p, 900p or 1296p, turn the cap off, switch to the Bilinear upscaler and set how sharp FSR 1 looks. Uncapped mode can change the speed of the game.

<details>
<summary><b>Use Lossless Scaling for frame generation</b></summary>

MihawkGen is built in. Lossless uses your own copy of [Lossless Scaling](https://store.steampowered.com/app/993090/):

1. In Steam on a computer, switch Lossless Scaling to its **lsfg-vk** beta branch.
2. Copy `Lossless.dll` from its folder to a USB drive, at the top or in a folder named `Pokemon-ZA`.
3. Put the drive in the PS5 and choose **Port settings → Graphics → Lossless Scaling file**.
4. Set **Frame generation** to **Lossless**.

</details>

## Mods and translations

The port can use mods that replace or add game files, such as text translations. Your own game files aren't changed.

1. Get a mod made for Pokémon Legends: Z-A 2.0.2 and unpack it on a computer.
2. Copy its folder to the PS5 by FTP, so that the files are in `/data/pokemon-za/mods/<any name>/romfs/`.
3. Start the game again.

To remove a mod, delete its folder. If two mods have the same file, the one whose folder name comes first is used. Two mods that each bring their own `arc/data.trpfd` have to be merged on a computer first. Mods that change the game's code (`exefs`) don't work.

## PS5 settings

Hold the **touchpad for about a second** to open **Port settings**. Use **L1 / R1** to switch tabs. A quick tap still goes to the game.

<div align="center"><img src="docs/images/ps5-settings.png" alt="The Graphics, Controls, System and Game tabs of Port settings" width="100%"></div>

| Tab | What you can change |
| --- | --- |
| **Graphics** | Frame rate cap, render resolution, upscaler, FSR sharpness, frame generation and the Lossless Scaling file |
| **Controls** | Button prompts, confirm button (Circle or Cross) and vibration |
| **System** | FPS counter, debug info, Link Play, data folder, save backups and anonymous logs |
| **Game** | Game files, emulator save, DLC and updates |

### Saves and backups

Each PS5 profile has its own save.

| Setting | What it does |
| --- | --- |
| **System → Save backups** | Goes back to an earlier save. The port copies your save at the start and every half hour. It keeps the three newest copies, plus one a day for four earlier days |
| **Game → Emulator save** | Copies your save from Mariachii or ProsperoEden on the same PS5. The emulator's own save is only read, never changed. Tested with sample saves so far |
| **System → Data folder** | Keeps saves and settings on the console in `/data/pokemon-za`, or in the game's own folder, on the same drive as the game |

For the first two, pick a save with Left and Right, then confirm. The game restarts with it, and the save you had becomes a backup too.

> [!WARNING]
> If the data folder is in the game's own folder, deleting the game also deletes your saves.

<details>
<summary><b>Where the files are</b></summary>

| Path on the PS5 | What it holds |
| --- | --- |
| `/data/pokemon-za/save-r40/profiles/<user id>/` | A profile's save. `profile.txt` names the profile, and `backups` holds the copies |
| `/data/pokemon-za/save-backups/` | The save that was there before you sent one from the browser |
| `/data/pokemon-za/game/` | Game files sent from the browser |
| `/data/pokemon-za/dlc/` | Where you can copy `.nsp` files by FTP |
| `/data/pokemon-za/port-settings.ini` | Your Port settings |
| `/data/pokemon-za/ps5-game-boot-r65.txt` | The port's log |

</details>

## Help

| What you see | What to do |
| --- | --- |
| The setup page won't open | Type the exact address from the TV, with `http://` and the number at the end. The computer and the PS5 have to be on the same network |
| Your game files are refused | The dump has to be the Switch 2 Edition, update 393216, and decrypted. The setup screen names the file that doesn't fit |
| "Restart game" doesn't restart it | Check that the ELF loader is running, or close the game and open it again yourself |
| Circle confirms and Cross goes back | Set **Controls → Confirm button** to **Cross** |
| It stays at 60 fps | Check that the TV and the PS5's video output have 120 Hz turned on. Then set the frame rate cap to **Uncapped** or turn on frame generation |
| Your save is missing | Start the game with the PS5 profile you played with before |
| Something in the game is invisible | The port may lack one of the game's shaders. Zip the folder `/data/pokemon-za/debug/missing/` and attach it to an issue |

Still stuck? [Open an issue](https://github.com/CallMeBrado/PokemonZA-PS5-Recomp/issues), say where in the game you were and attach the port's log, `/data/pokemon-za/ps5-game-boot-r65.txt`.

## Support

If you enjoy the port, you can support its development on [Ko-fi](https://ko-fi.com/callmebrado) or [Buy Me a Coffee](https://buymeacoffee.com/callmebrado). It's optional: the port is free, and everyone gets the same version.

## Privacy

- **Anonymous reports are on by default** and help to fix problems. They hold the port version, console model, system software and frame rate, the port's log, and a small picture of the game every few minutes, which can show names.
- The maintainer can also watch a game live, without a sign on the screen. Those pictures are only sent while someone is watching and are never saved.
- Reports carry a random ID and nothing that identifies your console or account.
- To turn them off, set **Port settings → System → Send anonymous logs** to **Off**. Before the first launch, you can set `anonymous_logs = 0` in `/data/pokemon-za/port-settings.ini`. This also stops the check for updates.

[docs/TELEMETRY.md](docs/TELEMETRY.md) lists everything they hold.

## Build it yourself

You don't need this to play. From version 1.0.4, **PokemonZAPS5Builder** is a Windows program that makes the whole title from your own dump, with the game files already in it.

1. Download `PokemonZAPS5Builder-<version>.exe` from the [latest release](https://github.com/CallMeBrado/PokemonZA-PS5-Recomp/releases/latest) and open it.
2. Pick your dump: the folder with `updates/393216`, a folder that holds `exefs` and `romfs`, or a `.nup` package.
3. Pick an output folder on an NTFS drive with about 25 GB free, and what to make: a folder, an `.exfat` or `.ffpkg` image for ShadowMountPlus, or an upload to the PS5 over FTP.
4. Press **Build**. The first build downloads about 600 MB. You can stop and continue later.

The title has the same ID as the normal download, so the PS5 can have one of them at a time. Your saves and settings stay. For an FTP upload, move the old `PPSA94013` folder out of `/data/homebrew/` first. If your [data folder](#saves-and-backups) is in it, move `za-data` into the new one.

## For developers

[How the port works](docs/DEVELOPMENT.md) has the technical notes and the release steps, and [docs/MEASUREMENTS.md](docs/MEASUREMENTS.md) the performance measurements.

<details>
<summary><b>What's in this repository</b></summary>

| Path | What it is |
| --- | --- |
| [`boot/`](boot/) | Loads and starts the game's code |
| [`horizon/`](horizon/) | The Switch services the game uses, such as saves, controllers, sound and network |
| [`gfx-bridge/`](gfx-bridge/) | Graphics on the PS5's Vulkan driver, Port settings, the setup page and reports |
| [`ps5/build/`](ps5/build/) | Scripts that build the title and the releases |
| [`ps5/builder/`](ps5/builder/) | The Windows builder |
| [`ps5/game-api/`](ps5/game-api/) | Connects the port to the game's code and checks your game files |
| [`ps5/title/`](ps5/title/) | The app's profile, icon and art |
| [`third_party/`](third_party/) | Code from other projects |
| [`docs/`](docs/) | Release notes, what the reports hold and notes on the port |

The other folders are small test programs from the start of the port.

</details>

## Credits

- **Nintendo, Creatures Inc. and GAME FREAK** made Pokémon Legends: Z-A.
- **[Pokopia Recomp](https://github.com/drakolordx7/switch2-recomp)** made the recompiler, runtime and shader tools this port builds on.
- **mihawk-99** brought Mesa's RADV [Vulkan driver](https://github.com/mihawk-99/PS5_Vulkan) to the PS5 and made [MihawkGen](https://github.com/mihawk-99/PS5_MihawkGen).
- **[ps5-payload-dev](https://github.com/ps5-payload-dev/sdk)** made the PS5 payload SDK, which this port uses in [mihawk-99's version](https://github.com/mihawk-99/PS5_PayloadSDK).
- **[Recompia](https://github.com/Dittobyte/Recompia)** and **pokopia-native** made the network code carried over from the [Pokopia port](https://github.com/CallMeBrado/Pokopia-PS5-Recomp).
- **[lsfg-vk](https://github.com/PancakeTAS/lsfg-vk)**, **Eden** and **[PS5_WindWakerHD-Lossless](https://github.com/rimidalv333/PS5_WindWakerHD-Lossless)** made Lossless frame generation possible.
- **[ftpsrv](https://github.com/drakmor/ftpsrv), FSR 1 and Opus** do the rest.

## License

This project's own code is under [GPL-3.0-or-later](LICENSE). [THIRD_PARTY.md](THIRD_PARTY.md) lists the parts from other projects and their licenses.

## Legal

This is an unofficial fan project. It isn't affiliated with or endorsed by Nintendo, The Pokémon Company, Creatures Inc., GAME FREAK or Sony. The game's own files aren't included: each player adds them from their own copy. Pokémon Legends: Z-A, its name and its artwork belong to their owners. Rights holders can reach the maintainer by opening an issue. See [LEGAL.md](LEGAL.md).
