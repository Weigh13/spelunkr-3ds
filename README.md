# SPELUNKR for 3DS (unofficial)

[![Downloads](https://img.shields.io/github/downloads/Weigh13/spelunkr-3ds/total?label=downloads)](https://github.com/Weigh13/spelunkr-3ds/releases) [![Latest release](https://img.shields.io/github/v/release/Weigh13/spelunkr-3ds)](https://github.com/Weigh13/spelunkr-3ds/releases/latest) [![YouTube](https://img.shields.io/badge/YouTube-The%20Logical%20Shaman-red?logo=youtube)](https://www.youtube.com/@thelogicalshaman) [![X](https://img.shields.io/badge/X-@LogicalShaman-black?logo=x)](https://x.com/LogicalShaman)

A fan-made, unofficial New 3DS app for **[spelunkr.tv](https://spelunkr.tv)**, cable TV built from the Internet Archive. Flip channels, browse the guide, read the chat, see reactions float by. Everything you watch is spelunkr.tv's live schedule, in sync with the website.

**Not made by or affiliated with spelunkr.tv.** All channels and programming belong to spelunkr.tv. Watch it on the web at **https://spelunkr.tv**.

<p align="center"><a href="https://www.youtube.com/@thelogicalshaman"><img src="docs/youtube-thumbnail.png" alt="SPELUNKR for 3DS: cable TV on your 3DS" width="640"></a></p>

<p align="center"><img src="docs/feature-tour.png" alt="SPELUNKR for 3DS: the guide, what's on now, chat and reactions, the remote with captions, and the channel dial" width="100%"></p>

## What's new in v1.1
- **Captions:** turn them on with the **CC** button on the remote (or Settings > SOUND > Captions). They show whenever a tape has a subtitle file on archive.org; the Stats tab tells you if this one does.
- **Screenshots:** push the **C-stick**. Both screens are saved to `/3ds/spelunkr3ds/screenshots/`.
- **In-app updates:** from now on, new versions install from **Settings > APP > Updates**.
- **Faster channel changes:** tapes you've watched before start in about 3 seconds instead of 9, and flipping channels never freezes the screen.
- **Smoother video** on 60 fps tapes and on tapes that used to stutter.
- **Bulletins:** news-style crawls when Wi-Fi drops or comes back, and when spelunkr.tv adds a channel.
- Tapes that have left archive.org now say so and wait for the next show, plus lots of smaller fixes.

**Coming soon:** SPELUNKR for Nintendo Switch and PC.

## Features
- Every spelunkr.tv channel, live and in sync with the website
- Guide with what's on now and next, and how many people are watching
- NOW tab: the show, its year, time left and what's up next
- Live chat (from Discord) and reactions that float over the picture
- Remote with keypad, last channel and **Spelunk** (random channel), or an old-school rotary dial
- Favorites, hidden channels, profiles and kid mode
- Station breaks with bump cards and music, waiting music and TV static
- Sleep timer, screen brightness, auto volume, optional VCR-style font
- Captions, screenshots and in-app updates (new in v1.1)

## Install
You need a **New 3DS, New 3DS XL or New 2DS XL** with custom firmware and FBI.

**Scan to install:** in FBI, choose **Remote Install → Scan QR Code** and point your 3DS camera at this code. It always installs the newest version.

<p align="center"><img src="docs/qr.png" alt="QR code: scan with FBI to install SPELUNKR for 3DS" width="240"></p>

**Or download it:** get `spelunkr3ds.cia` from the [latest release](../../releases/latest) and install it with FBI.

**Updating:** from v1.1 on, use **Settings > APP > Updates** inside the app. From v1.0, scan the code again (or install the new `.cia`) over the old version. Your settings are kept.

## Controls
D-pad or touch to browse the guide, **A** watch, **B** previous channel, **X** hide a channel, **Y** pause, **L/R** tabs, **SELECT** settings, **circle pad** zoom, **L+R+Y** lock the controls, **C-stick** screenshot, **CC** on the remote tab for captions.

## Support
SPELUNKR for 3DS is free. If you enjoy it, you can support development on **[Patreon](https://www.patreon.com/cw/TheLogicalShaman)**, and follow along on **[YouTube](https://www.youtube.com/@thelogicalshaman)** and **[X](https://x.com/LogicalShaman)**.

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
