#!/bin/bash
set -eu

SCRIPT_DIR=$(cd "$(dirname "$0")" && pwd)
# PLATFORM: the Hub system the plugins are for (harmony-ng payload/source/ota_source.h).
#   v4         uClibc-ng 1.0.24 (Bootlin 2017.05, 32-bit time_t): the binaries go to <plugin>/bin/
#              (committed: a dev install pulls them) and dist/<id>-plugin.tar.gz
#   v4-time64  uClibc-ng 1.0.59 (Bootlin 2026.08-1, 64-bit time_t, an ABI break): the binaries go
#              to build/v4-time64/<plugin>/bin/, the manifest gets "platform": "v4-time64", the
#              archive is dist/<id>-plugin-v4-time64.tar.gz. Build it before v4: the v4 build
#              writes repository.json and adds these archives as release blocks.
PLATFORM="${PLATFORM:-v4}"
case "$PLATFORM" in
    v4) TC_DIRS="mips32--uclibc--stable" ;;   # Bootlin 2017.05 unpacks without its version
    v4-time64) TC_DIRS="mips32--uclibc--stable-2026.08-1*" ;;
    *) echo "[!] Unknown PLATFORM $PLATFORM (v4 or v4-time64)" >&2; exit 1 ;;
esac
# Toolchain and BearSSL: TOOLCHAIN_BIN and BEARSSL_DIR when set (CI), else from the
# harmony-hub-control checkout next to this repo (or HARMONY_REPO_ROOT)
REPO_ROOT="${HARMONY_REPO_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)/harmony-hub-control}"
if [ -z "${TOOLCHAIN_BIN:-}" ]; then
    for d in $TC_DIRS; do
        for t in "$REPO_ROOT"/build/toolchains/$d/bin; do
            [ -d "$t" ] && [ -z "${TOOLCHAIN_BIN:-}" ] && TOOLCHAIN_BIN="$t"
        done
    done
fi
if [ -n "${TOOLCHAIN_BIN:-}" ] && [ -d "$TOOLCHAIN_BIN" ]; then
    export PATH="$TOOLCHAIN_BIN:$PATH"
fi

CC="mips-buildroot-linux-uclibc-gcc"
AR="mips-buildroot-linux-uclibc-ar"
STRIP="mips-buildroot-linux-uclibc-strip"
# Unused functions and data dropped at link time (BearSSL is large, the plugins use little of it)
CFLAGS="-Wall -Os -s -ffunction-sections -fdata-sections -Wl,--gc-sections"

PLUGINS_ROOT="$SCRIPT_DIR"
# The toolchain's C library decides the platform (as harmony-ng build/compile_all.sh reads it): a
# wrong TOOLCHAIN_BIN must not give plugins that name the other platform
if printf '#include <features.h>\n' | $CC -dM -E -x c - 2>/dev/null | grep -q '__UCLIBC_USE_TIME64__'; then
    CC_PLATFORM=v4-time64
else
    CC_PLATFORM=v4
fi
if [ "$CC_PLATFORM" != "$PLATFORM" ]; then
    echo "[!] $(command -v $CC || echo $CC) builds for $CC_PLATFORM, not PLATFORM=$PLATFORM (set TOOLCHAIN_BIN)" >&2
    exit 1
fi
if [ "$PLATFORM" = v4 ]; then
    OUT="$PLUGINS_ROOT"
    SUFFIX=""
else
    OUT="$PLUGINS_ROOT/build/$PLATFORM"
    SUFFIX="-$PLATFORM"
fi
BEARSSL_DIR="${BEARSSL_DIR:-$REPO_ROOT/build/tmp/bearssl}"
if [ ! -d "$BEARSSL_DIR/src" ]; then
    echo "[!] BearSSL sources not found in $BEARSSL_DIR (set BEARSSL_DIR)" >&2
    exit 1
fi

echo "=== Building Harmony-NG Plugins for MIPS32 ($PLATFORM) ==="
echo "Toolchain: $(command -v $CC)"
echo "Plugins directory: $PLUGINS_ROOT"

# 1. BearSSL static library, one per platform (rebuilt when the stamp of its build flags differs)
BEARSSL_FLAGS="-Os -fPIC -ffunction-sections -fdata-sections"
BEARSSL_LIB_DIR="$PLUGINS_ROOT/build/$PLATFORM/bearssl"
if [ ! -f "$BEARSSL_LIB_DIR/libbearssl.a" ] || [ "$(cat "$BEARSSL_LIB_DIR/libbearssl.flags" 2>/dev/null)" != "$BEARSSL_FLAGS" ]; then
    echo "[*] Compiling BearSSL library for MIPS..."
    mkdir -p "$BEARSSL_LIB_DIR"
    (
        cd "$BEARSSL_LIB_DIR"
        rm -f libbearssl.a ./*.o
        C_FILES=$(find "$BEARSSL_DIR/src" -name '*.c' ! -name 'brssl.c' ! -name 'test_*.c')
        $CC $BEARSSL_FLAGS -I"$BEARSSL_DIR/inc" -I"$BEARSSL_DIR/src" -c $C_FILES
        $AR rcs libbearssl.a ./*.o
        rm -f ./*.o
        echo "$BEARSSL_FLAGS" > libbearssl.flags
        echo "[+] libbearssl.a built: $(ls -lh libbearssl.a | awk '{print $5}')"
    )
fi

# The Hub's /data/harmony/lib/libbearssl.so.0 (firmware with shared BearSSL): same commit, same
# exported names. The plugins link it instead of a static copy (android-tv: 36 KB, not 100 KB),
# and list it in "requires_libs". Only for linking: the archive ships no library.
BEARSSL_SO_DIR="$PLUGINS_ROOT/build/$PLATFORM/bearssl_so"
mkdir -p "$BEARSSL_SO_DIR"
{ echo "{ global:"; grep -v '^#' "$PLUGINS_ROOT/scripts/bearssl_exports.txt" | sed '/^$/d; s/$/;/'; echo "local: *; };"; } > "$BEARSSL_SO_DIR/exports.map"
$CC -shared -s -Wl,--gc-sections -Wl,--version-script="$BEARSSL_SO_DIR/exports.map" \
    -Wl,-soname,libbearssl.so.0 -o "$BEARSSL_SO_DIR/libbearssl.so.0" \
    -Wl,--whole-archive "$BEARSSL_LIB_DIR/libbearssl.a" -Wl,--no-whole-archive
BEARSSL_LINK="-I$BEARSSL_DIR/inc -L$BEARSSL_SO_DIR -l:libbearssl.so.0"

mkdir -p "$OUT/openwebif/bin"
$CC $CFLAGS -I"$PLUGINS_ROOT/common" "$PLUGINS_ROOT/openwebif/openwebif.c" -o "$OUT/openwebif/bin/openwebif"
$STRIP "$OUT/openwebif/bin/openwebif"

# 2. roku-ecp
echo "[*] Compiling roku-ecp..."
mkdir -p "$OUT/roku-ecp/bin"
$CC $CFLAGS "$PLUGINS_ROOT/roku-ecp/roku_ecp.c" -o "$OUT/roku-ecp/bin/roku_ecp"
$STRIP "$OUT/roku-ecp/bin/roku_ecp"
echo "[+] roku_ecp binary built: $(ls -lh "$OUT/roku-ecp/bin/roku_ecp" | awk '{print $5}')"

# 3. ps5-wake
echo "[*] Compiling ps5-wake..."
mkdir -p "$OUT/ps5-wake/bin"
$CC $CFLAGS "$PLUGINS_ROOT/ps5-wake/ps5_wake.c" -o "$OUT/ps5-wake/bin/ps5_wake"
$STRIP "$OUT/ps5-wake/bin/ps5_wake"
$CC $CFLAGS "$PLUGINS_ROOT/ps5-wake/ps5_page.c" -o "$OUT/ps5-wake/bin/ps5_page"
$STRIP "$OUT/ps5-wake/bin/ps5_page"
cp "$PLUGINS_ROOT/ps5-wake/ps5_wake_helper.sh" "$OUT/ps5-wake/bin/ps5_wake_helper.sh"
chmod +x "$OUT/ps5-wake/bin/ps5_wake_helper.sh"
echo "[+] ps5_wake binary built: $(ls -lh "$OUT/ps5-wake/bin/ps5_wake" | awk '{print $5}')"

# 4. switch2-wake
echo "[*] Compiling switch2-wake..."
mkdir -p "$OUT/switch2-wake/bin"
$CC $CFLAGS "$PLUGINS_ROOT/switch2-wake/switch2_wake.c" -o "$OUT/switch2-wake/bin/switch2_wake"
$STRIP "$OUT/switch2-wake/bin/switch2_wake"
echo "[+] switch2_wake binary built: $(ls -lh "$OUT/switch2-wake/bin/switch2_wake" | awk '{print $5}')"

# 5. Plugins on the shared headers in common/: build_c <dir> <source> <binary> [link flags]
build_c() {
    echo "[*] Compiling $1..."
    mkdir -p "$OUT/$1/bin"
    $CC $CFLAGS -I"$PLUGINS_ROOT/common" "$PLUGINS_ROOT/$1/$2" -o "$OUT/$1/bin/$3" ${4:-}
    $STRIP "$OUT/$1/bin/$3"
    echo "[+] $3 binary built: $(ls -lh "$OUT/$1/bin/$3" | awk '{print $5}')"
}
build_c wol wol.c wol
build_c sony-bravia sony_bravia.c sony_bravia
build_c onkyo-eiscp onkyo_eiscp.c onkyo_eiscp
build_c samsung-tv samsung_tv.c samsung_tv "$BEARSSL_LINK"
build_c lg-webos lg_webos.c lg_webos "$BEARSSL_LINK"
build_c fire-tv fire_tv.c fire_tv "$BEARSSL_LINK"
build_c android-adb android_adb.c android_adb "$BEARSSL_LINK"
build_c ps5-remote ps5_remote.c ps5_remote "$BEARSSL_LINK"
build_c ps5-ava ps5_ava.c ps5_ava "$PLUGINS_ROOT/ps5-ava/third_party/monocypher/monocypher.c"
build_c apple-tv apple_tv.c apple_tv "$BEARSSL_LINK"

# 6. android-tv
echo "[*] Compiling android-tv with the Hub's BearSSL..."
mkdir -p "$OUT/android-tv/bin"
$CC $CFLAGS -I"$PLUGINS_ROOT/common" "$PLUGINS_ROOT/android-tv/android_tv.c" -o "$OUT/android-tv/bin/android_tv" $BEARSSL_LINK
$STRIP "$OUT/android-tv/bin/android_tv"
echo "[+] android_tv binary built: $(ls -lh "$OUT/android-tv/bin/android_tv" | awk '{print $5}')"

# The plugins run on the Linux 6.18 Hub system (shared uClibc-ng, the toolchain's own C library):
# the stock uClibc 0.9.30 limits (no <ctype.h>, __ctype_*_loc) are gone
for b in openwebif/bin/openwebif roku-ecp/bin/roku_ecp ps5-wake/bin/ps5_wake ps5-wake/bin/ps5_page switch2-wake/bin/switch2_wake wol/bin/wol \
         sony-bravia/bin/sony_bravia onkyo-eiscp/bin/onkyo_eiscp fire-tv/bin/fire_tv android-adb/bin/android_adb samsung-tv/bin/samsung_tv lg-webos/bin/lg_webos ps5-remote/bin/ps5_remote \
         ps5-ava/bin/ps5_ava android-tv/bin/android_tv apple-tv/bin/apple_tv; do
    # A library other than libc must be in the manifest's requires_libs: the Hub then refuses
    # the install on firmware without it, instead of a plugin that cannot start
    for lib in $(mips-buildroot-linux-uclibc-readelf -d "$OUT/$b" | sed -n 's/.*NEEDED.*\[\(.*\)\]/\1/p'); do
        # the C library and its loader (uClibc-ng 1.0.59 names ld-uClibc.so.1, as the Hub's own programs)
        case "$lib" in libc.so.0|ld-uClibc.so.*) continue ;; esac
        if ! python3 -c 'import json,sys; sys.exit(sys.argv[2] not in json.load(open(sys.argv[1], encoding="utf-8-sig")).get("requires_libs", []))' \
            "$PLUGINS_ROOT/${b%%/*}/manifest.json" "$lib"; then
            echo "[!] $b needs $lib, which ${b%%/*}/manifest.json does not list in requires_libs" >&2
            exit 1
        fi
    done
done

# 7. Package into dist/. The archives are reproducible (sorted names, no times or owners, modes
# not taken from the umask: 0644/0755), so the same binaries always give the same SHA-256.
mkdir -p "$PLUGINS_ROOT/dist"
for p in openwebif roku-ecp ps5-wake switch2-wake wol sony-bravia onkyo-eiscp fire-tv android-adb samsung-tv lg-webos ps5-remote ps5-ava android-tv apple-tv; do
    echo "[*] Packaging $p..."
    if [ "$PLATFORM" != v4 ]; then
        # the manifest names the platform: the Hub refuses a plugin of another platform
        python3 -c 'import json,sys; m=json.load(open(sys.argv[1], encoding="utf-8-sig")); m["platform"]=sys.argv[3]; open(sys.argv[2], "w", encoding="utf-8", newline="\n").write(json.dumps(m, indent=2, ensure_ascii=False) + "\n")' \
            "$PLUGINS_ROOT/$p/manifest.json" "$OUT/$p/manifest.json" "$PLATFORM"
    fi
    tar --sort=name --mtime='@0' --owner=0 --group=0 --numeric-owner --mode='u+rwX,go+rX,go-w' \
        -cf - -C "$OUT/${p}" manifest.json bin/ | gzip -n -9 > "$PLUGINS_ROOT/dist/${p}-plugin${SUFFIX}.tar.gz"
    echo "[+] Created dist/${p}-plugin${SUFFIX}.tar.gz ($(ls -lh "$PLUGINS_ROOT/dist/${p}-plugin${SUFFIX}.tar.gz" | awk '{print $5}'))"
done

# 8. repository.json from the manifests, with the SHA-256 of each archive just built (for local
# testing: the release workflow rewrites it from the published release assets). The v4 build
# writes it: v4-time64 archives in dist/ become release blocks of their entries.
if [ "$PLATFORM" = v4 ]; then
    python3 "$PLUGINS_ROOT/scripts/gen_repository.py" "$PLUGINS_ROOT" "$PLUGINS_ROOT/dist"
fi
echo "=== All plugins compiled and packaged successfully! ==="
