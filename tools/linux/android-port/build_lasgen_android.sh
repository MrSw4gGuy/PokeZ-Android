#!/bin/bash
# The game code generator for the public APK (runtime/gamebuild.c on the phone): CPython's official Android build
# (python.org, the version and sha256 pinned here), liblasgen.so (lasgen_android.c) linked against it, and the parts of
# its standard library a generator run needs - into $OUT (build/android/lasgen), for make_project.sh GAMEBUILD=1:
#   liblasgen.so, libpython3.14.so   -> the APK's lib folder (programs run only from there)
#   python/lib/python3.14/...        -> assets/gamebuild/python (unpacked to <res>/python: PyConfig.home)
#   LICENSE.txt                      -> assets/licenses/python-LICENSE.txt
set -euo pipefail
WORK=${WORK:-/root/lasrecomp}
OUT=${OUT:-$WORK/build/android/lasgen}
NDK=${NDK:-/opt/android-ndk}
PYVER=3.14.9
PYSHA=e2601ffefb36bd34f49e8743d7ba3dad793bb4478fe879d45773311868b85cc5
NAME=python-$PYVER-aarch64-linux-android
DL=$WORK/build/python-dl
N=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin

mkdir -p "$DL"
[ -f "$DL/$NAME.tar.gz" ] || curl -fL --proto '=https' -o "$DL/$NAME.tar.gz" "https://www.python.org/ftp/python/$PYVER/$NAME.tar.gz"
GOT=$(sha256sum "$DL/$NAME.tar.gz" | cut -d' ' -f1)
[ "$GOT" = "$PYSHA" ] || { echo "$NAME.tar.gz: sha256 $GOT, expected $PYSHA"; exit 1; }
if [ "$(cat "$DL/$NAME/.ok" 2>/dev/null)" != "$PYSHA" ]; then
    rm -rf "$DL/$NAME" && mkdir -p "$DL/$NAME"
    tar xzf "$DL/$NAME.tar.gz" -C "$DL/$NAME"
    echo "$PYSHA" > "$DL/$NAME/.ok"
fi
P=$DL/$NAME/prefix
LIB=$P/lib/python3.14

rm -rf "$OUT" && mkdir -p "$OUT/python/lib"
echo "=== liblasgen.so ==="
# ($ORIGIN: libpython3.14.so is beside it in the lib folder - an executable has no other way to find it there)
"$N/clang" --target=aarch64-linux-android31 -O2 -fPIE -pie -Wall -I"$P/include/python3.14" \
    "$WORK/tools/linux/android-port/lasgen_android.c" -L"$P/lib" -lpython3.14 -Wl,-rpath,'$ORIGIN' \
    -Wl,-z,max-page-size=16384 -o "$OUT/liblasgen.so"
cp "$P/lib/libpython3.14.so" "$OUT/"

echo "=== standard library (what a generator run can import) ==="
# all of it but tests, GUI and packaging tools, documentation data, and what needs the TLS / SQLite libraries we
# don't ship; lib-dynload without its test and TLS / hashing / database modules
cp -R "$LIB" "$OUT/python/lib/"
L=$OUT/python/lib/python3.14
rm -rf "$L"/{test,idlelib,tkinter,turtledemo,ensurepip,pydoc_data,sqlite3,venv,config-3.14-aarch64-linux-android,_pyrepl,__phello__} \
       "$L"/site-packages "$L"/turtle.py
find "$L" -name '__pycache__' -type d -prune -exec rm -rf {} +
find "$L/lib-dynload" -name '*.so' | grep -E '/(_test|_ctypes_test|_xxtestfuzz|xxlimited|xxsubtype|_ssl|_hashlib|_sqlite3|_remote_debugging)' | xargs rm -f
cp "$LIB/../../../LICENSE.txt" "$OUT/LICENSE.txt" 2>/dev/null || cp "$(find "$DL/$NAME" -name 'LICENSE*' | head -1)" "$OUT/LICENSE.txt"
echo "liblasgen.so $(du -h "$OUT/liblasgen.so" | cut -f1), libpython3.14.so $(du -h "$OUT/libpython3.14.so" | cut -f1)," \
     "stdlib $(find "$L" -type f | wc -l) files, $(du -sh "$L" | cut -f1)"
"$N/llvm-readelf" -d "$OUT/liblasgen.so" | grep -E "NEEDED|RUNPATH" | sed 's/^ */  /'
echo "LASGEN OK"
