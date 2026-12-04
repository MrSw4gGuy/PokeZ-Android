#!/bin/bash
# Assemble the Gradle project at build/android/app from SDL3's own Android template plus the libraries the
# Makefile already produced.
#
# Gradle does not build any native code here. Everything native is prebuilt - libmain.so from
# `make PLATFORM=android`, lasgame.so from the generator, and the four cross-built dependencies - so the APK step
# is packaging only. That keeps one build system for the C and avoids teaching Gradle about the generator.
set -euo pipefail
WORK=${WORK:-/root/lasrecomp}
NDK=${NDK:-/opt/android-ndk}
SDLT=$WORK/build/android/deps-build/sdl/android-project
DEPS=$WORK/build/android/deps
APP=$WORK/build/android/app
PKG=org.recomp.za
PKGDIR=org/recomp/za
JNI=$APP/app/src/main/jniLibs/arm64-v8a
# GAME_BUILD: the build folder whose libmain.so and lasgame.so go in (build_gamelib_android.sh BREL): one per game
GAME_BUILD=${GAME_BUILD:-$WORK/build/android}
# NO_GAMELIB=1: leave lasgame.so out even when GAME_BUILD has one - the public APK (za_apk.sh PUBLIC=1), which must
# never carry game code (it is recompiled from the player's own dump). APP_ID / APP_LABEL: which app it installs as;
# the public one has an id of its own, so it sits beside the personal build on the same phone instead of replacing it
# (a different signing key would refuse the update anyway). The Java package (PKG, the namespace) stays the same.
NO_GAMELIB=${NO_GAMELIB:-0}
# GAMEBUILD=1: what the start screen builds the game code with (runtime/gamebuild.c) - zig as libzig.so (from ZIG,
# fetch_zig_android.sh), and in assets/gamebuild/ (unpacked by runtime/platform/android.c) zig's C headers, the game
# code's headers and entry file, and bionic's headers for them (the NDK's). The public APK has it; the personal one
# ships lasgame.so ready-made and doesn't need its ~60 MB.
GAMEBUILD=${GAMEBUILD:-0}
ZIG=${ZIG:-$WORK/build/android/zig}
LASGEN=${LASGEN:-$WORK/build/android/lasgen}  # (the generator: build_lasgen_android.sh)
APP_ID=${APP_ID:-org.recomp.za}
APP_LABEL=${APP_LABEL:-ZA Recomp}

[ -f "$GAME_BUILD/libmain.so" ] || { echo "no libmain.so in $GAME_BUILD: build_gamelib_android.sh first"; exit 1; }

echo "=== project skeleton from SDL3's template ==="
rm -rf "$APP"
mkdir -p "$APP/app/src/main/java/$PKGDIR" "$JNI"
# the Java glue, the Gradle wrapper and the resources come from SDL unchanged: SDLActivity is what loads our
# library and drives the Android lifecycle
cp -R "$SDLT/app/src/main/java/org" "$APP/app/src/main/java/"
cp -R "$SDLT/app/src/main/res" "$APP/app/src/main/"
# our launcher icon over SDL's (icon/make_icon.py draws it)
cp -R "$(dirname "$0")/icon/res/." "$APP/app/src/main/res/"
cp -R "$SDLT/gradle" "$APP/"
cp "$SDLT/gradlew" "$SDLT/gradlew.bat" "$APP/"
chmod +x "$APP/gradlew"

echo "=== our Activity ==="
cat > "$APP/app/src/main/java/$PKGDIR/ZARecompActivity.java" <<JAVA
package $PKG;

import android.os.Bundle;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import org.libsdl.app.SDLActivity;

/** SDLActivity does the whole Android side; this adds which libraries to load, in what order, and the full screen. */
public class ZARecompActivity extends SDLActivity {
    // Always the whole screen: no status bar at the top, no navigation bar (a swipe from the edge shows them for a
    // moment). SDL hides them only while the game asks for fullscreen, and with the old setSystemUiVisibility flags
    // (deprecated since Android 11), so they came back on the start screen and after Android's file picker or the
    // notification shade. Done again each time the window gets the focus back. The camera cutout is drawn over too.
    private void hideSystemBars() {
        Window w = getWindow();
        if (w == null) return;
        w.setDecorFitsSystemWindows(false);
        WindowManager.LayoutParams lp = w.getAttributes();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        w.setAttributes(lp);
        WindowInsetsController c = w.getInsetsController();
        if (c != null) {
            c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            c.hide(WindowInsets.Type.systemBars());
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        hideSystemBars();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
    }

    @Override
    protected String[] getLibraries() {
        // dependencies before dependents: the dynamic linker has no search path inside an APK
        // no "c++_shared": libmain.so carries libc++ statically. Loading the NDK's copy globally crashed
        // HWUI's Vulkan startup inside Qualcomm's gralloc, before any of our own code ran.
        return new String[] {
            "SDL3",
            "avutil", "swscale", "avcodec", "avformat",
            "shaderc_shared",
            "main",            // libmain.so: the runtime, which dlopens lasgame.so itself
        };
    }
}
JAVA

echo "=== manifest ==="
cat > "$APP/app/src/main/AndroidManifest.xml" <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android">

    <!-- Vulkan 1.3 is what the renderer needs; saying so keeps the app off devices that cannot run it -->
    <uses-feature android:name="android.hardware.vulkan.version" android:version="0x403000" android:required="true" />
    <uses-feature android:name="android.hardware.gamepad" android:required="false" />
    <uses-feature android:name="android.hardware.touchscreen" android:required="false" />

    <application
        android:label="ZA Recomp"
        android:icon="@mipmap/ic_launcher"
        android:theme="@style/AppTheme"
        android:allowBackup="false"
        android:hardwareAccelerated="true"
        android:hasFragileUserData="true">

        <activity
            android:name=".ZARecompActivity"
            android:label="ZA Recomp"
            android:exported="true"
            android:alwaysRetainTaskState="true"
            android:launchMode="singleInstance"
            android:screenOrientation="sensorLandscape"
            android:preferMinimalPostProcessing="true"
            android:configChanges="layoutDirection|locale|orientation|uiMode|screenLayout|screenSize|smallestScreenSize|keyboard|keyboardHidden|navigation">
            <intent-filter>
                <action android:name="android.intent.action.MAIN" />
                <category android:name="android.intent.category.LAUNCHER" />
            </intent-filter>
        </activity>
    </application>
</manifest>
XML
# (the heredoc is quoted, so the label goes in afterwards; '|' as the delimiter: a label may hold '/')
sed -i "s|android:label=\"ZA Recomp\"|android:label=\"$APP_LABEL\"|" "$APP/app/src/main/AndroidManifest.xml"

echo "=== gradle files ==="
cat > "$APP/settings.gradle" <<'GRADLE'
pluginManagement {
    repositories { google(); mavenCentral(); gradlePluginPortal() }
}
dependencyResolutionManagement {
    repositories { google(); mavenCentral() }
}
rootProject.name = "ZARecomp"
include ':app'
GRADLE

cat > "$APP/build.gradle" <<'GRADLE'
plugins {
    id 'com.android.application' version '8.7.3' apply false
}
GRADLE

cat > "$APP/gradle.properties" <<'GRADLE'
org.gradle.jvmargs=-Xmx4096m
android.useAndroidX=true
android.nonTransitiveRClass=true
GRADLE

cat > "$APP/app/build.gradle" <<'GRADLE'
plugins { id 'com.android.application' }

android {
    namespace "org.recomp.za"
    compileSdk 35

    defaultConfig {
        applicationId "org.recomp.za"
        // 31 because that is what the native code was compiled against (ANDROID_API in the Makefile)
        minSdk 31
        targetSdk 35
        versionCode 1
        versionName "0.1"
        ndk { abiFilters 'arm64-v8a' }
    }

    // No externalNativeBuild: every .so is prebuilt by the Makefile and dropped into jniLibs.
    sourceSets { main { jniLibs.srcDirs = ['src/main/jniLibs'] } }

    // aapt's default leaves out asset folders starting with "_" (and hidden files): Python's standard library has some
    // the generator needs (compression/_common, zipfile/_path - assets/gamebuild/python). Only version-control and OS
    // litter stays out.
    androidResources { ignoreAssetsPattern '!.svn:!.git:!.ds_store:!*.scc:!CVS:!thumbs.db:!picasa.ini:!*~' }

    packagingOptions {
        jniLibs {
            // Extracted to a real directory on install rather than mmap'd from the APK: the runtime dlopens
            // lasgame.so by path (runtime/gamelib.c), which needs a file to exist. Costs disk, buys simplicity.
            useLegacyPackaging true
        }
    }

    buildTypes {
        debug { debuggable true; jniDebuggable true }
    }

    compileOptions {
        sourceCompatibility JavaVersion.VERSION_17
        targetCompatibility JavaVersion.VERSION_17
    }
}
GRADLE
sed -i "s|applicationId \"org.recomp.za\"|applicationId \"$APP_ID\"|" "$APP/app/build.gradle"

echo "=== native libraries into jniLibs/arm64-v8a ==="
cp "$GAME_BUILD/libmain.so" "$JNI/"
for l in libSDL3.so libavformat.so libavcodec.so libavutil.so libswscale.so libshaderc_shared.so; do
    cp "$DEPS/lib/$l" "$JNI/"
done
# libadrenotools' hook libraries (build_adrenotools.sh): its linker namespace loads them from the app's lib folder when a
# custom Vulkan driver is chosen (LARECOMP_VK_DRIVER, runtime/platform/android_vk.c)
for l in libhook_impl.so libmain_hook.so; do
    cp "$WORK/build/android/adrenotools/src/hook/$l" "$JNI/"
done
mkdir -p "$APP/app/src/main/assets/licenses"
cp "$WORK/third_party/libadrenotools/LICENSE" "$APP/app/src/main/assets/licenses/libadrenotools-LICENSE.txt"
# libc++_shared is deliberately NOT packaged: see the Makefile's android LDFLAGS

echo "=== bundled free fonts into assets/fonts (with their licences) ==="
# the same third_party/fonts files the desktop builds ship beside the executable; runtime/platform/android.c unpacks
# them to internal storage at start (an APK's lib directory only holds .so files). The SIL OFL asks for its text to
# travel with the font, so the licences go too.
A=$APP/app/src/main/assets/fonts
mkdir -p "$A"
cp "$WORK/third_party/fonts/BIZUDPGothic/BIZUDPGothic-Regular.ttf" "$A/"
cp "$WORK/third_party/fonts/BIZUDPGothic/OFL.txt" "$A/BIZUDPGothic-OFL.txt"
cp "$WORK/third_party/fonts/DejaVu/DejaVuSans.ttf" "$A/"
cp "$WORK/third_party/fonts/DejaVu/LICENSE" "$A/DejaVu-LICENSE.txt"
# (the Snapdragon GSR upscaler's BSD-3 licence asks for its notice with every binary)
mkdir -p "$APP/app/src/main/assets/licenses"
cp "$WORK/third_party/sgsr/LICENSE" "$APP/app/src/main/assets/licenses/SnapdragonGSR-LICENSE.txt"
ls -1 "$A" | sed 's/^/  /'
# the recompiled game itself, if it has been built (and this is not the public APK)
if [ "$NO_GAMELIB" = 1 ]; then
    echo "  (public APK: no lasgame.so - the player builds the game code from their own files)"
elif [ -f "$GAME_BUILD/lasgame.so" ]; then
    cp "$GAME_BUILD/lasgame.so" "$JNI/"
else
    echo "  (no lasgame.so yet - the APK will install but have no game code)"
fi

if [ "$GAMEBUILD" = 1 ]; then
    echo "=== game code builder (zig + headers) ==="
    [ -x "$ZIG/zig" ] || { echo "no zig in $ZIG: fetch_zig_android.sh first"; exit 1; }
    cp "$ZIG/zig" "$JNI/libzig.so"
    G=$APP/app/src/main/assets/gamebuild
    rm -rf "$G" && mkdir -p "$G/zig-lib/std" "$G/gamelib-src/sys"
    cp -R "$ZIG/lib/include" "$G/zig-lib/"
    : > "$G/zig-lib/std/std.zig"
    for f in runtime/cpu.h runtime/simd.h runtime/simd_fp.h runtime/gamelib.h tools/gamelib_entry.c runtime/hle/hle_symbols.txt; do
        cp "$WORK/$f" "$G/gamelib-src/"
    done
    # bionic's headers: exactly what the game code's own pull in, as the NDK's clang resolves them for this target
    NB=$NDK/toolchains/llvm/prebuilt/linux-x86_64
    SYSI=$(realpath "$NB/sysroot/usr/include")
    HDRS=$(cd "$WORK" && for f in runtime/cpu.h tools/gamelib_entry.c; do
        "$NB/bin/clang" --target=aarch64-linux-android31 -Iruntime -x c -M "$f" | tr ' \\' '\n\n' | grep '\.h$'; done | sort -u)
    for h in $HDRS; do
        r=$(realpath -m "$h")
        case "$r" in $SYSI/*) rel=${r#$SYSI/}; mkdir -p "$G/gamelib-src/sys/$(dirname "$rel")"; cp "$r" "$G/gamelib-src/sys/$rel" ;; esac
    done
    # the generator: liblasgen.so + CPython in the lib folder, Python's standard library and gen.py's sources (with the
    # data it reads beside itself: rando/, ../runtime/game_addresses) in assets - laid out as <res>/python, <res>/lasgen
    [ -x "$LASGEN/liblasgen.so" ] || { echo "no liblasgen.so in $LASGEN: build_lasgen_android.sh first"; exit 1; }
    cp "$LASGEN/liblasgen.so" "$LASGEN/libpython3.14.so" "$JNI/"
    cp -R "$LASGEN/python" "$G/"
    mkdir -p "$G/lasgen/tools/rando" "$G/lasgen/runtime/game_addresses"
    for f in gen.py lifter.py analyze.py nso.py flagfuse.py regpromote.py za_patches.py patches.py game_addresses.py \
             pchtxt.py simd_c.py lasgen_uc.py; do
        cp "$WORK/tools/$f" "$G/lasgen/tools/"
    done
    cp "$WORK/tools/linux/android-port/lasgen_android.py" "$G/lasgen/tools/"
    cp "$WORK/tools/rando/patch_variants.json" "$G/lasgen/tools/rando/"
    cp "$WORK"/runtime/game_addresses/*.h "$G/lasgen/runtime/game_addresses/"
    cp "$LASGEN/LICENSE.txt" "$APP/app/src/main/assets/licenses/python-LICENSE.txt"
    # Turnip for Adreno 8xx (fetch_turnip_android.sh): a driver package as the menu imports them (meta.json + library),
    # installed into <data root>/drivers at the first start and chosen there on those GPUs (runtime/platform/android.c)
    TURNIP=${TURNIP:-$WORK/build/android/turnip}
    [ -f "$TURNIP/libvulkan_freedreno.so" ] || { echo "no Turnip in $TURNIP: fetch_turnip_android.sh first"; exit 1; }
    T=$APP/app/src/main/assets/turnip
    mkdir -p "$T"
    cp "$TURNIP/libvulkan_freedreno.so" "$T/"
    printf '{"name": "Turnip Gen8 v39 (Mesa 27.0.0-devel)", "libraryName": "libvulkan_freedreno.so"}\n' > "$T/meta.json"
    cp "$WORK/tools/linux/android-port/turnip-LICENSE.txt" "$APP/app/src/main/assets/licenses/turnip-LICENSE.txt"
    (cd "$G" && find . -type f ! -name files.txt | sed 's|^\./||' | sort > files.txt)
    # (and the public APK's first-run settings: runtime/platform/android.c unpacks them for runtime/paths.c)
    cp "$WORK/tools/linux/android-port/za-default-android.ini" "$APP/app/src/main/assets/za-default.ini"
    cp "$ZIG/LICENSE" "$APP/app/src/main/assets/licenses/zig-LICENSE.txt"
    cp "$NB/sysroot/NOTICE" "$APP/app/src/main/assets/licenses/bionic-headers-LICENSE.txt"
    echo "  libzig.so $(du -h "$JNI/libzig.so" | cut -f1), liblasgen.so + libpython3.14.so; assets/gamebuild: $(wc -l < "$G/files.txt") files, $(du -sh "$G" | cut -f1) ($(find "$G/gamelib-src/sys" -name '*.h' | wc -l) bionic headers)"
fi

echo
echo "=== jniLibs ==="
ls -lh "$JNI" | tail -n +2 | while read -r _ _ _ _ size _ _ _ name; do printf '  %-26s %s\n' "$name" "$size"; done
echo "  total: $(du -sh "$JNI" | cut -f1)"
echo
echo "project at $APP"
