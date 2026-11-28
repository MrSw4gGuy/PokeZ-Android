#!/bin/bash
# The Z-A APK after a runtime change: libmain.so rebuilt in build/android-za (lasgame.so, from build_za.sh, is left as
# it is - a runtime change does not touch the game code), then the project and the APK with that build folder's two
# libraries. Two kinds:
# - personal (the default): carries game code generated from the player's own dump - for their own devices only,
#   never shared or published;
# - PUBLIC=1: the same runtime without lasgame.so, as its own app (org.pokez.android, "PokeZ-Android", beside the
#   personal one on a phone), for GitHub. The player builds the game code from their own files. A check at the end
#   fails the build if anything but the known libraries and assets got into it.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
WORK=${WORK:-/root/lasrecomp}
PUBLIC=${PUBLIC:-0}
if [ "$PUBLIC" = 1 ]; then
    OUT=${OUT:-"/mnt/d/Claude/Recomp/Pokemon Legends ZA/PokeZ-Android-public.apk"}
else
    OUT=${OUT:-"/mnt/d/Claude/Recomp/Pokemon Legends ZA/ZARecomp-za-debug.apk"}
fi
BREL=build/android-za
N=/opt/android-ndk/toolchains/llvm/prebuilt/linux-x86_64/bin

[ "$PUBLIC" = 1 ] || [ -f "$WORK/$BREL/lasgame.so" ] || { echo "no $BREL/lasgame.so: build_za.sh first"; exit 1; }

echo "=== sync + compile check (build_android.sh) ==="
bash "$HERE/build_android.sh" 2>&1 | grep -E "objects:|error:|RUNTIME OK"
cd "$WORK"

echo "=== libmain.so ($BREL) ==="
make -j"$(nproc)" PLATFORM=android DEPS="$WORK/build/android/deps" GEN=generated-android-za B="$BREL" "$BREL/libmain.so" \
    > /root/za_libmain.log 2>&1 || { echo "FAIL: make"; tail -20 /root/za_libmain.log; exit 1; }
ls -lh "$BREL/libmain.so" | sed 's/.* \([0-9.]*[MK]\) .*/size: \1/'
# a -shared link leaves undefined symbols for load time: one the overlay calls into the menu would only show up as a
# dlopen failure on the phone, so check here that it is defined
# (the list read whole first: grep -q stopping early would SIGPIPE llvm-nm, and pipefail call that a miss)
DEF=$("$N/llvm-nm" -D --defined-only "$BREL/libmain.so")
for s in menu_toggle_from_touch touch_overlay_event touch_overlay_draw; do
    grep -w "$s" <<<"$DEF" >/dev/null || { echo "FAIL: $s not defined in libmain.so"; exit 1; }
done
echo "touch overlay symbols: defined"
# and every symbol it leaves undefined must come from a library it names (the NDK's system ones, the deps): an upstream
# merge brought plat_is_link (a platform call android.c lacked) and zlib's inflateInit2_ (no -lz yet) - both linked
# fine and failed only at the phone's dlopen ("cannot locate symbol"). make -B on the link: flags aren't prerequisites
SR=/opt/android-ndk/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/lib/aarch64-linux-android/31
NEED=$("$N/llvm-readelf" -d "$BREL/libmain.so" | grep -oE 'NEEDED.*\[[^]]+\]' | grep -oE '\[[^]]+\]' | tr -d '[]')
PROV=$(for l in $NEED; do f="$SR/$l"; [ -f "$f" ] || f="$WORK/build/android/deps/lib/$l"; [ -f "$f" ] && "$N/llvm-nm" -D --defined-only "$f"; done 2>/dev/null \
       | awk '{print $NF}' | sed 's/@.*//' | sort -u)
MISS=$(comm -23 <("$N/llvm-nm" -D --undefined-only "$BREL/libmain.so" | awk '{print $NF}' | sed 's/@.*//' | sort -u) <(echo "$PROV"))
[ -z "$MISS" ] || { echo "FAIL: libmain.so needs symbols no library it names provides:"; echo "$MISS" | head -20; exit 1; }
echo "libmain.so undefined symbols: all provided"

echo "=== project + APK ==="
if [ "$PUBLIC" = 1 ]; then
    # (with the game code builder: the player's phone compiles lasgame.so from their own files - runtime/gamebuild.c)
    bash "$HERE/fetch_zig_android.sh"
    bash "$HERE/build_lasgen_android.sh" | tail -6
    bash "$HERE/fetch_turnip_android.sh"
    NO_GAMELIB=1 GAMEBUILD=1 APP_ID=org.pokez.android APP_LABEL="PokeZ-Android" GAME_BUILD="$WORK/$BREL" \
        bash "$HERE/make_project.sh" | tail -14
else
    GAME_BUILD="$WORK/$BREL" bash "$HERE/make_project.sh" | tail -12
fi
bash "$HERE/build_apk.sh" | tail -14
APK=$(find "$WORK/build/android/app/app/build/outputs/apk" -name '*.apk' | head -1)

if [ "$PUBLIC" = 1 ]; then
    echo "=== public APK: nothing of the game inside ==="
    # an allow list, not a deny list: a new library or asset has to be added here on purpose (and its licence with it),
    # so nothing generated from a dump - lasgame.so, generated C, a font or shader cache from the player's files -
    # can ride along unnoticed
    LIST=$(unzip -Z1 "$APK")
    BAD=$(grep -vE '^(AndroidManifest\.xml|resources\.arsc|assets/za-default\.ini|assets/turnip/(meta\.json|libvulkan_freedreno\.so)|classes[0-9]*\.dex|META-INF/.*|res/.*|kotlin/.*|DebugProbesKt\.bin|assets/fonts/(BIZUDPGothic-Regular\.ttf|BIZUDPGothic-OFL\.txt|DejaVuSans\.ttf|DejaVu-LICENSE\.txt)|assets/licenses/[A-Za-z0-9_-]+-LICENSE\.txt|lib/arm64-v8a/(libmain|libSDL3|libavformat|libavcodec|libavutil|libswscale|libshaderc_shared|libhook_impl|libmain_hook|libzig|liblasgen|libpython3\.14)\.so|assets/gamebuild/(python/lib/python3\.14/.*|lasgen/(tools/[a-z_]+\.py|tools/rando/patch_variants\.json|runtime/game_addresses/[a-z0-9_]+\.h)|files\.txt|zig-lib/(include/.*|std/std\.zig)|gamelib-src/(cpu\.h|simd\.h|simd_fp\.h|gamelib\.h|gamelib_entry\.c|hle_symbols\.txt|sys/.*\.h)))$' <<<"$LIST" || true)
    [ -z "$BAD" ] || { echo "FAIL: not on the public APK's list:"; echo "$BAD" | head -20; exit 1; }
    echo "entries: $(wc -l <<<"$LIST"), all on the list (no lasgame.so)"
fi
cp "$APK" "$OUT"
echo "copied to $OUT"
echo "ZA APK OK"
