# Pokémon Legends: Z-A on PS5

Explore Lumiose City in a native PS5 port of the Nintendo Switch 2 Edition. The game's code runs directly on the
PS5, without an emulator. Unofficial and fan-made, see [LEGAL.md](LEGAL.md).

> [!NOTE]
> The game isn't included. You need your own dump of the **Nintendo Switch 2 Edition, update 393216**. On the first
> launch you send it to the PS5 from a computer's browser.

## Features

- **60 fps** at 1080p in most places. Uncapped and frame generation modes are there for 120 Hz TVs.
- **720p to 1440p rendering** with FSR 1 upscaling to 4K.
- **PlayStation, Xbox or Nintendo button prompts** in menus and texts, with Circle or Cross to confirm.
- **Vibration** on the DualSense.
- **A save for each PS5 profile,** with automatic backups you can restore in the menu.
- **Your own save** can be brought over on the setup page.

## How far it is tested

The main story is tested up to Rank V and the battle with Rogue Mega Absol, where the mission "The Secrets of Mega
Evolution" begins. A new game was also started on a clean install.

Not tested:

- The story after that point.
- The Mega Dimension DLC.
- Online play.
- The original Switch version of the game doesn't work.

Known issues:

- Short stutters the first time something new appears. They don't come back later.
- Busy places can drop to around 48 fps for a moment.
- There is no sound from the controller's speaker and no light bar colors.

Please [open an issue](https://github.com/CallMeBrado/PokemonZA-PS5-Recomp/issues) if something goes wrong, and say
where in the game you were.

## What you need

| | |
| --- | --- |
| **PS5** | Jailbroken, with [ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus) and an ELF loader on port 9021 (such as etaHEN or elfldr) running |
| **Game** | Your own decrypted dump of the Switch 2 Edition, update 393216: an uncompressed `.nup` package, or the `exefs` and `romfs` folders |
| **Computer** | A browser on the same network as the PS5, to send the game once |
| **Space** | About 0.7 GB for the app and 6 GB for the game files |

## Install

**RecompStore:** find the game and choose **Install**.

**By hand:** unzip `PPSA94013-<version>.zip` from the latest release and copy the `PPSA94013` folder to
`/data/homebrew/` by FTP. Run ShadowMountPlus and wait until the game is on the home screen.

### First launch

1. The TV shows an address like `http://192.168.1.20:8080`. Open it in a browser on a computer on the same network.
2. Drop your `.nup` on the page, or the folder that holds `exefs` and `romfs`. Your whole dump folder works too.
3. To bring a save, drop the file named `main` from it on the same page.
4. Choose **Restart game** on the TV.

If the transfer stops, send the same files again. Files that already arrived are skipped.

You can also copy `exefs` and `romfs` by FTP to `/data/homebrew/PPSA94013/game/`.

### Update

Keep `/data/pokemon-za/`: it holds your saves, settings and the game files you sent. Install the update in RecompStore,
or copy the new folder over the old one without deleting it first.

## Port settings

Hold the DualSense touchpad for one second. L1 and R1 switch between the tabs.

| Setting | Choices |
|---|---|
| Frame rate cap | 30, 60 or uncapped |
| Frame generation | Off, MihawkGen, or Lossless Scaling with your own `Lossless.dll`; needs the FSR 1 upscaler |
| Render resolution | 720p to 1440p ([details](docs/DEVELOPMENT.md#render-resolution)) |
| Upscaler, FSR sharpness | FSR 1 or bilinear, and how strongly FSR sharpens |
| Button prompts, Confirm button | PlayStation, Xbox or Nintendo |
| Vibration | Strength |
| Save backups | Restore one of the copies made automatically |
| Data folder | Where the port keeps its files |

Uncapped mode can change the speed of the game.

## Privacy

The port sends anonymous reports with its log and small screenshots to the maintainer, to find and fix problems. To turn
them off, set **Port settings > System > Send anonymous logs** to **Off**. What they contain:
[docs/TELEMETRY.md](docs/TELEMETRY.md).

## More

- [How the port works](docs/DEVELOPMENT.md)
- [Measurements from the bring-up](docs/MEASUREMENTS.md)
- [Third-party code and licenses](THIRD_PARTY.md)

GPL-3.0-or-later.
