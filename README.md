# SPELUNKR for 3DS (unofficial)

[![Downloads](https://img.shields.io/github/downloads/Weigh13/spelunkr-3ds/total?label=downloads)](https://github.com/Weigh13/spelunkr-3ds/releases) [![Latest release](https://img.shields.io/github/v/release/Weigh13/spelunkr-3ds)](https://github.com/Weigh13/spelunkr-3ds/releases/latest) [![YouTube](https://img.shields.io/badge/YouTube-The%20Logical%20Shaman-red?logo=youtube)](https://www.youtube.com/@thelogicalshaman)

A fan-made, unofficial New 3DS app for **[spelunkr.tv](https://spelunkr.tv)**, cable TV built from the Internet Archive. Flip channels, browse the guide, read the chat, see reactions float by. Everything you watch is spelunkr.tv's live schedule, in sync with the website.

**Not made by or affiliated with spelunkr.tv.** All channels and programming belong to spelunkr.tv. Watch it on the web at **https://spelunkr.tv**.

<p align="center"><a href="https://www.youtube.com/@thelogicalshaman"><img src="docs/youtube-thumbnail.png" alt="SPELUNKR for 3DS: cable TV on your 3DS" width="640"></a></p>

<p align="center">
  <img src="docs/screenshots/guide.png" alt="Guide tab: the channel list under the show that is playing" width="260">
  <img src="docs/screenshots/chat.png" alt="Chat tab: live chat and reactions under MST3K" width="260">
  <img src="docs/screenshots/remote-dial.png" alt="Remote tab: the channel dial" width="260">
</p>
<p align="center"><em>Real screenshots from a New 3DS: the guide, live chat with reactions, and the channel dial.</em></p>

## Install
You need a **New 3DS, New 3DS XL or New 2DS XL** with custom firmware and FBI.

**Scan to install:** in FBI, choose **Remote Install → Scan QR Code** and point your 3DS camera at this code. It always installs the newest version.

<p align="center"><img src="docs/qr.png" alt="QR code: scan with FBI to install SPELUNKR for 3DS" width="240"></p>

**Or download it:** get `spelunkr3ds.cia` from the [latest release](../../releases/latest) and install it with FBI.

**Updating:** scan the code again (or install the new `.cia`) over the old version. Your settings are kept.

## Controls
D-pad or touch to browse the guide, **A** watch, **B** previous channel, **X** hide a channel, **Y** pause, **L/R** tabs, **SELECT** settings, **circle pad** zoom, **L+R+Y** lock the controls.

## Support
SPELUNKR for 3DS is free. If you enjoy it, you can support development on **[Patreon](https://www.patreon.com/cw/TheLogicalShaman)**, and follow along on **[YouTube](https://www.youtube.com/@thelogicalshaman)**.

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
- Requests identify themselves as `spelunkr-3ds/1.0` and back off when something fails.

## Building
GitHub Actions builds the `.cia` and `.3dsx` on every push (see `.github/workflows/build.yml`); pushing a `v*` tag publishes a Release. Locally: devkitPro (devkitARM, libctru, citro2d, citro3d, 3ds-curl, 3ds-mbedtls) plus makerom and bannertool, then `sh scripts/fetch-deps.sh && make cia` in `3ds/`.

## License
GPL-3.0 (see `LICENSE`). Third-party components and fonts are listed in `THIRD_PARTY.md`.
