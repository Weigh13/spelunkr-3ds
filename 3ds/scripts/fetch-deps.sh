#!/bin/sh
# Fetches third-party sources for the standalone 3DS build into source/third_party/.
#   QuickJS-ng (MIT)  - runs spelunkr.tv's own scheduler
#   faad2 (GPL-2)     - AAC audio from archive.org tapes
#   CA bundle (MPL)   - HTTPS trust roots (curl.se)
set -e
cd "$(dirname "$0")/.."
TP=source/third_party
mkdir -p "$TP" romfs
QJS_SHA=${QJS_SHA:-dce8c0bb3b5ddbfbae05c4cd5c1345b05719c0df}   # commit validated against the website
FAAD_REF=${FAAD_REF:-2.11.4}
if [ ! -d "$TP/quickjs" ]; then
  git init -q "$TP/quickjs" && git -C "$TP/quickjs" fetch -q --depth 1 https://github.com/quickjs-ng/quickjs.git "$QJS_SHA" && git -C "$TP/quickjs" checkout -q FETCH_HEAD
fi
[ -d "$TP/faad2" ] || git clone -q --depth 1 --branch "$FAAD_REF" https://github.com/knik0/faad2.git "$TP/faad2"
# QuickJS has a no-threads mode for DOS (DJGPP); use the same branches on the 3DS.
sed -i 's/defined(__DJGPP)/(defined(__DJGPP) || defined(__3DS__))/g; s/^#ifdef __DJGPP$/#if defined(__DJGPP) || defined(__3DS__)/' \
    "$TP/quickjs/cutils.h" "$TP/quickjs/quickjs.c"
[ -n "$SKIP_CA" ] || [ -f romfs/cacert.pem ] || curl -fsSL -o romfs/cacert.pem https://curl.se/ca/cacert.pem
# minimp3 (CC0) - MP3 station-break music
MP3_SHA=${MP3_SHA:-142823796ab8efa55e1bf11406028f3be77ecceb}
[ -f "$TP/minimp3.h" ] || curl -fsSL -o "$TP/minimp3.h" "https://raw.githubusercontent.com/lieff/minimp3/$MP3_SHA/minimp3.h"
# VCR-style fonts: VT323 + Share Tech Mono (both SIL Open Font License, see fonts/OFL-*.txt),
# pre-rendered into one glyph atlas (fonts/retro_atlas.png, table in source/retro_font.h)
# and converted here to the 3DS texture format: 4-bit alpha, 64 KB. Optional: without it
# the app uses the system font.
TEX3DS=$(command -v tex3ds || echo "${DEVKITPRO:-/opt/devkitpro}/tools/bin/tex3ds")
rm -f romfs/retro.bcfnt romfs/desc.bcfnt
if [ -f fonts/retro_atlas.png ] && [ -x "$TEX3DS" ]; then
  "$TEX3DS" -f a4 -z none -o romfs/retro.t3x fonts/retro_atlas.png && echo "font atlas ready ($(wc -c < romfs/retro.t3x) bytes)" || echo "font atlas: conversion failed - system font"
else
  echo "font atlas: not available - system font"
fi
echo "deps ready"
