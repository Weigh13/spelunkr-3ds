# SPELUNKR for 3DS (unofficial)

[![Downloads](https://img.shields.io/github/downloads/Weigh13/spelunkr-3ds/total?label=downloads)](https://github.com/Weigh13/spelunkr-3ds/releases) [![Latest release](https://img.shields.io/github/v/release/Weigh13/spelunkr-3ds)](https://github.com/Weigh13/spelunkr-3ds/releases/latest) [![YouTube](https://img.shields.io/badge/YouTube-The%20Logical%20Shaman-red?logo=youtube)](https://www.youtube.com/@thelogicalshaman) [![X](https://img.shields.io/badge/X-@LogicalShaman-black?logo=x)](https://x.com/LogicalShaman) [![Ko-fi](https://img.shields.io/badge/Ko--fi-Support-ff5e5b?logo=kofi&logoColor=white)](https://ko-fi.com/thelogicalshaman)

A fan-made, unofficial New 3DS app for **[spelunkr.tv](https://spelunkr.tv)**, cable TV built from the Internet Archive. Flip channels, browse the guide, read the chat, see reactions float by. Everything you watch is spelunkr.tv's live schedule, in sync with the website.

**Not made by or affiliated with spelunkr.tv.** All channels and programming belong to spelunkr.tv. Watch it on the web at **https://spelunkr.tv**.

**On a Switch or PC?** There's **[SPELUNKR for Switch](https://github.com/Weigh13/spelunkr-switch)** and **[SPELUNKR for PC](https://github.com/Weigh13/spelunkr-pc)** (Windows and Linux) too, and your 3DS can be their remote.

<p align="center"><a href="https://www.youtube.com/@thelogicalshaman"><img src="docs/youtube-thumbnail.png" alt="SPELUNKR for 3DS: cable TV on your 3DS" width="640"></a></p>

<p align="center"><img src="docs/feature-tour.png" alt="SPELUNKR for 3DS: the live guide, what's on now with captions, chat and reactions, the remote, the channel dial, bulletins, station breaks and favorites" width="100%"></p>

## New in v1.2.2

- **Status lights off:** Settings > WATCH > Status lights > Off turns off the power and Wi-Fi lights while you watch, for a dark room (the charging light stays on). They come back when you quit.
- **Easier updates:** when an update is out, press **SELECT** to go straight to installing it. Once it's installed, SPELUNKR restarts into the new version by itself.
- **Smoother video** on many tapes that used to stutter, and waking the 3DS from sleep tunes the channel back in once instead of twice.

## What's new in v1.2

<p align="center"><img src="docs/whats-new-v1.2.png" alt="What's new in SPELUNKR for 3DS v1.2: favorites, a sharper picture, a TV remote for PC and Switch, reactions on the picture, reorganized settings and fixes" width="100%"></p>

- **Favorites:** press **X** on a channel in the guide for a menu: favorite the show (every episode gets a gold star, and a bulletin tells you when it comes on), favorite the channel (a star next to it in the guide), or hide the channel.
- **Sharper picture:** the top screen now runs in the New 3DS's 800-pixel-wide mode, so tapes keep twice the detail across (3D is off).
- **TV remote for SPELUNKR on [PC](https://github.com/Weigh13/spelunkr-pc) / [Switch](https://github.com/Weigh13/spelunkr-switch):** Settings > APP > TV remote. Pair with the 4-digit code shown on the TV, then change channels, volume, captions and zoom from your 3DS, send reactions, and see what's on.
- **Reactions** now use Twemoji art and float over the picture.
- **Settings reorganized** into PICTURE, SOUND, WATCH and APP, with a description of each setting on the top screen.
- **Fixes:** sound no longer drifts ahead of the picture on tapes with gaps in their audio, more memory for HD tapes, much less buffering with the TV remote on, channels that fail to tune try again by themselves, plus lots of smaller fixes.

**Updating from v1.1 or later:** Settings > APP > Updates.

**Out now:** [SPELUNKR for Switch](https://github.com/Weigh13/spelunkr-switch) and [SPELUNKR for PC](https://github.com/Weigh13/spelunkr-pc). Pair your 3DS as their remote in Settings > APP > TV remote.

## Features
- Every spelunkr.tv channel, live and in sync with the website
- Guide with what's on now and next, and how many people are watching
- NOW tab: the show, its year, time left and what's up next
- Live chat (from Discord) and reactions that float over the picture
- Remote with keypad, last channel and **Spelunk** (random channel), or an old-school rotary dial
- Favorite shows and channels (with a bulletin when a favorite comes on), hidden channels, profiles and kid mode
- Station breaks with bump cards and music, waiting music and TV static
- Sleep timer, screen brightness, status lights off, auto volume, optional VCR-style font
- Captions, screenshots and in-app updates
- Sharp 800-pixel top screen, and a TV remote for SPELUNKR on PC / Switch (new in v1.2)

## Install
You need a **New 3DS, New 3DS XL or New 2DS XL** with custom firmware and FBI.

**Scan to install:** in FBI, choose **Remote Install → Scan QR Code** and point your 3DS camera at this code. It always installs the newest version.

<p align="center"><img src="docs/qr.png" alt="QR code: scan with FBI to install SPELUNKR for 3DS" width="240"></p>

**Or download it:** get `spelunkr3ds.cia` from the [latest release](../../releases/latest) and install it with FBI.

**Updating:** from v1.1 on, use **Settings > APP > Updates** inside the app (from v1.2.2 on, the app then restarts into the new version by itself). From v1.0, scan the code again (or install the new `.cia`) over the old version. Your settings are kept.

## Controls
D-pad or touch to browse the guide, **A** watch, **B** previous channel, **X** favorite / hide menu, **Y** pause, **L/R** tabs, **SELECT** settings, **circle pad** zoom, **L+R+Y** lock the controls, **C-stick** screenshot, **CC** on the remote tab for captions.

## Support
SPELUNKR for 3DS is free. If you enjoy it, you can support development on **[Ko-fi](https://ko-fi.com/thelogicalshaman)**, and follow along on **[YouTube](https://www.youtube.com/@thelogicalshaman)** and **[X](https://x.com/LogicalShaman)**.

### Bitcoin
Prefer Bitcoin? Scan the code with any Bitcoin wallet, or copy the address:

<p><img src="docs/btc-qr.png" alt="Bitcoin donation QR code" width="180"></p>

```
bc1q9sn79g47dqwhwcr5sq68gps5d0hxyudelnv6g3
```

Every show on spelunkr.tv comes from the **[Internet Archive](https://archive.org)**, a non-profit library that keeps these tapes online for everyone. Please consider **[donating to them](https://archive.org/donate)** too.

## Reporting problems
Open an Issue with the newest file from `/3ds/spelunkr3ds/logs/` on your SD card, the channel number, and what you saw.

## How it works
- The schedule comes from spelunkr.tv's published timetable (`data.spelunkr.tv/timetable.json` and its per-channel day files), so the app always matches the site.
- Videos stream directly from the Internet Archive and are decoded with the New 3DS hardware video decoder.
- Captions come from the subtitle files archive.org keeps next to many tapes.
- Requests identify themselves as `spelunkr-3ds/1.0` and back off when something fails.

## Building
GitHub Actions builds the `.cia` and `.3dsx` on every push (see `.github/workflows/build.yml`); pushing a `v*` tag publishes a Release. Locally: devkitPro (devkitARM, libctru, citro2d, citro3d, 3ds-curl, 3ds-mbedtls) plus makerom and bannertool, then `sh scripts/fetch-deps.sh && make cia` in `3ds/`.

## License
GPL-3.0 (see `LICENSE`). Third-party components and fonts are listed in `THIRD_PARTY.md`.
