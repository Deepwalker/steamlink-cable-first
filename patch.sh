#!/bin/sh
# Steam Link: cable first. "sh patch.sh" puts the patch in, "sh patch.sh remove" takes it out.
# After a SteamVR update run it again: if Valve changed the driver, the patch says so in
# ~/.local/share/Steam/logs/vrlink_cable.txt and leaves Steam Link as Valve made it.
cd "$(dirname "$0")" || exit 1
D=${VRLINK_DIR:-$HOME/.local/share/Steam/steamapps/common/SteamVR/drivers/vrlink/bin/linux64}
ours() { grep -q vrlink_cable.txt "$1" 2>/dev/null; }
pgrep -x 'vrserver|vrmonitor' >/dev/null && { echo "Close SteamVR first"; exit 1; }
if [ "$1" = remove ]; then
    ours "$D/driver_vrlink.so" && mv -f "$D/driver_vrlink_valve.so" "$D/driver_vrlink.so"
    echo "Patch removed"; exit 0
fi
[ cable.so -nt cable.c ] && [ cable.so -nt encoder.c ] || gcc -O2 -fPIC -shared -fvisibility=hidden -o cable.so cable.c encoder.c -ldl -lpthread -lm || exit 1
ours "$D/driver_vrlink.so" || cp -pf "$D/driver_vrlink.so" "$D/driver_vrlink_valve.so" || exit 1
cp cable.so "$D/.new" && chmod 755 "$D/.new" && mv -f "$D/.new" "$D/driver_vrlink.so" && echo "Patch installed"
