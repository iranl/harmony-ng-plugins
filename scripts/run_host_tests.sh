#!/bin/bash
# Host tests of the plugins (x86 gcc, no Hub needed):
#  - device templates: checked against the Hub's limits, devices/index.json up to date
#  - gen_repository.py: the release every Hub runs at the top level, newer ones in "next"
#  - android-tv key names, app links and generated client certificate (test_android_tv.c)
#  - android-tv against a fake TV over TLS (test_fake_tv.py: holds, releases owed to the TV,
#    stale repeats, errors, a TV that does not ping, lost sessions)
# Needs gcc, python3, openssl, and BearSSL sources in BEARSSL_DIR. Host BearSSL is built once
# into $WORK/bearssl_host.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)

echo "[*] device templates (devices/*.json and devices/index.json)"
python3 "$ROOT/scripts/device_templates.py" "$ROOT"
python3 "$ROOT/scripts/test_device_templates.py"
echo "[*] repository.json generator (top level and next releases)"
python3 "$ROOT/scripts/test_gen_repository.py"
: "${BEARSSL_DIR:?set BEARSSL_DIR to the BearSSL source tree}"
WORK="${WORK:-$ROOT/build/host_tests}"
LIB="$WORK/bearssl_host/libbearssl.a"
mkdir -p "$WORK"
echo "[*] OpenWebif against a simulated receiver"
gcc -Wall -Werror -I"$ROOT/common" "$ROOT/openwebif/openwebif.c" -o "$WORK/openwebif"
timeout 30 python3 "$ROOT/openwebif/test.py" "$WORK/openwebif"

if [ ! -f "$LIB" ]; then
    echo "[*] Building BearSSL for the host..."
    mkdir -p "$WORK/bearssl_host/o"
    (cd "$BEARSSL_DIR" && for f in $(find src -name '*.c'); do
        gcc -O2 -Iinc -Isrc -c "$f" -o "$WORK/bearssl_host/o/$(echo "$f" | tr / _).o"
    done)
    ar rcs "$LIB" "$WORK"/bearssl_host/o/*.o
fi

echo "[*] android-tv self-check"
gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/android-tv/test_android_tv.c" "$LIB" -o "$WORK/atv_selfcheck"
"$WORK/atv_selfcheck"

echo "[*] android-tv fake TV"
E2E="$WORK/atv_e2e"
rm -rf "$E2E" && mkdir -p "$E2E"
gcc -Wall -Werror -DATV_DATA_DIR="\"$E2E/data\"" -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
    "$ROOT/android-tv/android_tv.c" "$LIB" -o "$E2E/android_tv"
timeout 180 python3 "$ROOT/android-tv/test_fake_tv.py" "$E2E/android_tv" "$E2E" || {
    echo "--- plugin log ---"; cat "$E2E/plugin.log"; exit 1; }

echo "[*] roku-ecp fake Roku"
gcc -Wall -Werror "$ROOT/roku-ecp/roku_ecp.c" -o "$WORK/roku_ecp"
timeout 60 python3 "$ROOT/roku-ecp/test_fake_roku.py" "$WORK/roku_ecp" "$WORK/roku_e2e" || {
    echo "--- plugin log ---"; cat "$WORK/roku_e2e/plugin.log"; exit 1; }

echo "[*] ps5-wake self-check"
gcc -Wall -Werror -Wno-unused-function "$ROOT/ps5-wake/test_ps5_wake.c" -o "$WORK/ps5_selfcheck"
"$WORK/ps5_selfcheck"
gcc -Wall -Werror "$ROOT/ps5-wake/ps5_page.c" -o "$WORK/ps5_page"
sh -n "$ROOT/ps5-wake/ps5_wake_helper.sh"

echo "[*] switch2-wake self-check"
gcc -Wall -Werror -Wno-unused-function "$ROOT/switch2-wake/test_switch2_wake.c" -o "$WORK/switch2_selfcheck"
"$WORK/switch2_selfcheck"
echo "[*] switch2-wake fake hub_btstack"
mkdir -p "$WORK/switch2_e2e"
gcc -Wall -Werror -DHUB_BTSTACK_SOCK="\"$WORK/switch2_e2e/bt.sock\"" "$ROOT/switch2-wake/switch2_wake.c" -o "$WORK/switch2_wake"
timeout 60 python3 "$ROOT/switch2-wake/test_fake_btstack.py" "$WORK/switch2_wake" "$WORK/switch2_e2e"

echo "[*] onkyo-eiscp self-check"
gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" "$ROOT/onkyo-eiscp/test_onkyo_eiscp.c" -o "$WORK/onkyo_eiscp_selfcheck"
"$WORK/onkyo_eiscp_selfcheck"

echo "[*] wol"
gcc -Wall -Werror -I"$ROOT/common" "$ROOT/wol/wol.c" -o "$WORK/wol"
timeout 60 python3 "$ROOT/wol/test_wol.py" "$WORK/wol" "$WORK/wol_e2e" || {
    echo "--- plugin log ---"; cat "$WORK/wol_e2e/plugin.log"; exit 1; }

# Plugins on common/ against fake devices (scripts/fake_ws.py): build_tv <dir> <source> <test> [cflags]
build_tv() {
    local d=$1 src=$2 t=$3
    shift 3
    echo "[*] $d against a fake device"
    gcc -Wall -Werror -I"$ROOT/common" -I"$BEARSSL_DIR/inc" "$@" "$ROOT/$d/$src" "$LIB" -o "$WORK/$d"
    rm -rf "$WORK/${d}_e2e"
    timeout 120 python3 "$ROOT/$d/$t" "$WORK/$d" "$WORK/${d}_e2e" || {
        echo "--- plugin log ---"; cat "$WORK/${d}_e2e/plugin.log"; exit 1; }
}
echo "[*] apple-tv self-check"
gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" "$ROOT/apple-tv/test_apple_tv.c" "$LIB" -o "$WORK/apple_tv_selfcheck"
"$WORK/apple_tv_selfcheck"

build_tv apple-tv apple_tv.c test_fake_apple_tv.py
build_tv sony-bravia sony_bravia.c test_fake_bravia.py -DBRAVIA_PORT=18080
build_tv fire-tv fire_tv.c test_fake_fire_tv.py -DTV_PORT=18080 -DDIAL_PORT=18009 -DWAKE_WAIT_MS=1500
echo "[*] android-adb self-check"
gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
    "$ROOT/android-adb/test_android_adb.c" "$LIB" -o "$WORK/adb_selfcheck"
"$WORK/adb_selfcheck" "$WORK/adb_selfcheck_data"
build_tv android-adb android_adb.c test_fake_adb.py -DREPLY_MS=1000 -DRUN_MS=3000 -DPAIR_MS=4000
build_tv samsung-tv samsung_tv.c test_fake_samsung.py -DIDLE_PING_MS=1500
build_tv lg-webos lg_webos.c test_fake_lg.py -DIDLE_PING_MS=1500
echo "[*] ps5-remote self-check"
gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
    "$ROOT/ps5-remote/test_ps5_remote.c" "$LIB" -o "$WORK/ps5_remote_selfcheck"
"$WORK/ps5_remote_selfcheck"
echo "[*] ps5-remote fake PS5"
E2E_PS5="$WORK/ps5_remote_e2e"
rm -rf "$E2E_PS5" && mkdir -p "$E2E_PS5"
gcc -Wall -Werror -Wno-unused-function -I"$BEARSSL_DIR/inc" -I"$ROOT/common" \
    -DPS5_DISCOVERY_PORT=29302 -DPS5_SESSION_PORT=29295 -DPS5_STREAM_PORT=29296 \
    -DPS5_REGIST_SETTLE_MS=10 -DPS5_WAKE_POLL_MS=80 -DPS5_WAKE_TIMEOUT_MS=3000 -DPS5_INTER_REPEAT_MS=40 \
    "$ROOT/ps5-remote/ps5_remote.c" "$LIB" -o "$E2E_PS5/ps5_remote"
timeout 60 python3 "$ROOT/ps5-remote/test_fake_ps5.py" "$E2E_PS5/ps5_remote" "$E2E_PS5" || {
    echo "--- plugin log ---"; cat "$E2E_PS5/plugin.log"; exit 1; }
echo "[*] ps5-ava self-check"
gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" -I"$ROOT/ps5-ava" \
    "$ROOT/ps5-ava/test_ps5_ava.c" "$ROOT/ps5-ava/third_party/monocypher/monocypher.c" -o "$WORK/ps5_ava_selfcheck"
"$WORK/ps5_ava_selfcheck"
echo "[*] ps5-ava fake PS5"
E2E_PS5_AVA="$WORK/ps5_ava_e2e"
rm -rf "$E2E_PS5_AVA" && mkdir -p "$E2E_PS5_AVA"
gcc -Wall -Werror -Wno-unused-function -I"$ROOT/common" -I"$ROOT/ps5-ava" \
    "$ROOT/ps5-ava/ps5_ava.c" "$ROOT/ps5-ava/third_party/monocypher/monocypher.c" -o "$E2E_PS5_AVA/ps5_ava"
timeout 60 python3 "$ROOT/ps5-ava/test_fake_ps5_ava.py" "$E2E_PS5_AVA/ps5_ava" "$E2E_PS5_AVA" || {
    echo "--- plugin log ---"; cat "$E2E_PS5_AVA/plugin.log"; exit 1; }
build_tv template my_plugin.c test_my_plugin.py
build_tv onkyo-eiscp onkyo_eiscp.c test_fake_onkyo.py

echo "[+] Host tests passed"
