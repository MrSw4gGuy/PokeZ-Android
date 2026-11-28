#!/bin/bash
# The compiler the public APK builds the game code with on the phone (runtime/gamebuild.c): zig's aarch64-linux release
# (a static binary: it runs on Android's kernel as it is), the version and sha256 tools/fetch_zig.sh pins - read from
# there, not copied, so the phone and the desktop builds move together. Not fetch_zig.sh itself: it replaces build/zig
# (the desktop's) and is part of the game code's id (GAMELIB_BASE_SRCS), so it is left as it is.
# Into $OUT (build/android/zig): zig and lib/. make_project.sh GAMEBUILD=1 takes from it only the binary (as
# libzig.so), lib/include (clang's own C headers, 14 MB) and an empty lib/std/std.zig, which zig checks for to accept
# a lib folder (ZIG_LIB_DIR) - `zig cc -c` and `zig ld.lld` need nothing else.
set -euo pipefail
WORK=${WORK:-/root/lasrecomp}
OUT=${OUT:-$WORK/build/android/zig}
F=$WORK/tools/fetch_zig.sh
VER=$(sed -n 's/^VER=\([0-9.]*\).*/\1/p' "$F")
SHA=$(sed -n 's/^ *aarch64-linux) *SHA=\([0-9a-f]*\).*/\1/p' "$F")
[ -n "$VER" ] && [ -n "$SHA" ] || { echo "no VER / aarch64-linux SHA in $F"; exit 1; }
NAME=zig-aarch64-linux-$VER
[ -x "$OUT/zig" ] && [ "$(cat "$OUT/.version" 2>/dev/null)" = "$NAME" ] && { echo "zig: $NAME already in $OUT"; exit 0; }
DL=$WORK/build/zig-dl
mkdir -p "$DL"
[ -f "$DL/$NAME.tar.xz" ] || curl -fL --proto '=https' -o "$DL/$NAME.tar.xz" "https://ziglang.org/download/$VER/$NAME.tar.xz"
GOT=$(sha256sum "$DL/$NAME.tar.xz" | cut -d' ' -f1)
[ "$GOT" = "$SHA" ] || { echo "$NAME.tar.xz: sha256 $GOT, expected $SHA"; exit 1; }
rm -rf "$OUT" "$DL/$NAME"
tar -xJf "$DL/$NAME.tar.xz" -C "$DL"
mv "$DL/$NAME" "$OUT"
echo "$NAME" > "$OUT/.version"
echo "zig: $NAME in $OUT ($(du -sh "$OUT" | cut -f1))"
