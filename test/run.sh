#!/bin/sh
# Runs Valve's own sending code on stand-in links, with the patch and without it.
# Works on a temporary copy, needs no headset and does not start SteamVR.
cd "$(dirname "$0")/.." || exit 1
V=${STEAMVR:-$HOME/.local/share/Steam/steamapps/common/SteamVR}
S=$V/drivers/vrlink/bin/linux64
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
O=$T/drivers/vrlink/bin/linux64; mkdir -p "$O" "$T/bin"; ln -s "$V/bin/linux64" "$T/bin/linux64"
[ -f "$S/driver_vrlink_valve.so" ] && F=$S/driver_vrlink_valve.so || F=$S/driver_vrlink.so
cp "$F" "$O/driver_vrlink_valve.so"
gcc -O2 -Wall -Wextra -fPIC -shared -fvisibility=hidden -o "$O/driver_vrlink.so" cable.c encoder.c -ldl -lpthread -lm || exit 1
gcc -O1 -w -o "$T/bench" test/bench.c -ldl || exit 1
export VRLINK_CABLE_LOG=$T/log.txt
"$T/bench" "$O/driver_vrlink.so" "$O/driver_vrlink_valve.so" > "$T/patched" 2>&1 &
"$T/bench" "$O/driver_vrlink_valve.so" "$O/driver_vrlink_valve.so" > "$T/valve" 2>&1
wait
echo "== with the patch"; cat "$T/patched"
echo "== log of the patch"; cat "$T/log.txt"
echo "== Valve's driver alone"; cat "$T/valve"
