# Third-party software

SPELUNKR 3DS builds on these projects. Their sources are downloaded at build time by
`3ds/scripts/fetch-deps.sh` (pinned versions) and are not stored in this repository.

| Project | Used for | License |
|---|---|---|
| [FAAD2](https://github.com/knik0/faad2) | AAC audio decoding | GPL-2.0-or-later |
| [QuickJS-ng](https://github.com/quickjs-ng/quickjs) | Runs spelunkr.tv's own schedule engine on the 3DS | MIT |
| [minimp3](https://github.com/lieff/minimp3) | MP3 audio decoding | CC0 (public domain) |
| [libctru](https://github.com/devkitPro/libctru), citro2d, citro3d | 3DS system libraries and graphics | zlib |
| [libcurl](https://curl.se/), mbedTLS, zlib (devkitPro portlibs) | Networking and HTTPS | curl / Apache-2.0 / zlib |
| [Mozilla CA bundle](https://curl.se/docs/caextract.html) | HTTPS trust roots | MPL-2.0 |

Because FAAD2 is GPL-licensed, SPELUNKR 3DS as a whole is released under the
GNU General Public License v3.0 or later (see `LICENSE`).

The waiting-room music, TV static, sound effects and HOME Menu jingle are generated
by the app's own code (or were made for it) - no recordings are included.

## Fonts (optional "VCR" style, Settings > PICTURE > Font)
- **VT323** (c) 2011 The VT323 Project Authors, SIL Open Font License 1.1, see `3ds/fonts/OFL-VT323.txt`.
- **Share Tech Mono** (c) 2012 Carrois Type Design, Ralph du Carrois, Reserved Font Name "Share", SIL Open Font License 1.1, see `3ds/fonts/OFL-ShareTechMono.txt`.

Both are included only as a pre-rendered glyph atlas (`3ds/fonts/retro_atlas.png`), a Modified Version under the OFL, distributed under the same license.

## Reaction art
The reaction icons (laugh, skull, shocked, fire, question, sad, heart) are **Twemoji** graphics,
(c) Twitter, Inc. and other contributors, licensed under **CC-BY 4.0**
(https://creativecommons.org/licenses/by/4.0/), from https://github.com/jdecked/twemoji (v15.0.0).
They are included as a small pre-rendered image in `3ds/source/react_atlas.h`.
