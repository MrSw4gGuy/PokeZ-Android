#!/bin/bash
# The Vulkan driver the public APK chooses on Adreno 8xx GPUs (runtime/platform/android.c plat_first_run_settings):
# Turnip, Mesa's open Adreno driver - StevenMXZ/Adreno-Tools-Drivers release v39, Turnip_Gen8_V39.zip (Mesa
# 27.0.0-devel, git-2648b2059f), the build the port is played with on the S25+: on its Adreno 830, FSR 2 looks right on
# it (Qualcomm's own driver: a pixelated image, 2026-11-28) and it runs cooler at the same frame rate. The library is
# checked by its own sha256 (the zip's isn't pinned: only what goes in the APK matters), fetched only when $OUT doesn't
# already hold it. Into $OUT (build/android/turnip): libvulkan_freedreno.so, for make_project.sh GAMEBUILD=1.
set -euo pipefail
WORK=${WORK:-/root/lasrecomp}
OUT=${OUT:-$WORK/build/android/turnip}
URL=https://github.com/StevenMXZ/Adreno-Tools-Drivers/releases/download/v39/Turnip_Gen8_V39.zip
SOSHA=398b838b5d0b82b46ba2a209f8c2bd47bf3245c1059d5eed950b1db342b5cb39
LIB=$OUT/libvulkan_freedreno.so
have() { [ -f "$LIB" ] && [ "$(sha256sum "$LIB" | cut -d' ' -f1)" = "$SOSHA" ]; }
if ! have; then
    DL=$WORK/build/turnip-dl
    rm -rf "$DL" && mkdir -p "$DL" "$OUT"
    curl -fL --proto '=https' -o "$DL/turnip.zip" "$URL"
    (cd "$DL" && unzip -q turnip.zip)
    SO=$(find "$DL" -name '*.so' | head -1)
    [ -n "$SO" ] || { echo "no .so in $URL"; exit 1; }
    cp "$SO" "$LIB"
    have || { echo "$URL: its library's sha256 is $(sha256sum "$LIB" | cut -d' ' -f1), expected $SOSHA"; rm -f "$LIB"; exit 1; }
fi
echo "turnip: $(du -h "$LIB" | cut -f1), sha256 ok"
