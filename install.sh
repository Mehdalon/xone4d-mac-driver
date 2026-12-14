#!/bin/sh
# Installs the Xone:4D driver on this Mac. Run it yourself in Terminal:   ./install.sh
# It asks for your password (sudo) because the driver folder belongs to the system.
# What it does, and nothing else:
#   1. copies build/Xone4D.driver  to /Library/Audio/Plug-Ins/HAL/
#   2. copies build/xone4d-midi    to /Library/Application Support/Xone4D/
#   3. copies the launch agent     to ~/Library/LaunchAgents/org.xone4d.midi.plist and starts it (MIDI ports)
#   4. restarts the audio server (coreaudiod). All sound on the Mac stops for a second or two;
#      close or save audio projects first.
# No kernel extension, no change to System Integrity Protection, no reboot. Undo with ./uninstall.sh
set -e
D="$(cd "$(dirname "$0")" && pwd)"
B="${BUILD_DIR:-$D/build}"
if [ "$(id -u)" = "0" ]; then
    echo "Run this as your normal user, not with sudo: it asks for the password itself." >&2
    exit 1
fi
if [ ! -d "$B/Xone4D.driver" ] || [ ! -x "$B/xone4d-midi" ]; then
    echo "Nothing built in $B. Run ./build.sh first." >&2
    exit 1
fi
if ! codesign --verify --strict "$B/Xone4D.driver" 2>/dev/null; then
    echo "$B/Xone4D.driver has no valid signature. Run ./build.sh again." >&2
    exit 1
fi
HAL="/Library/Audio/Plug-Ins/HAL"
SUP="/Library/Application Support/Xone4D"
AGENT="$HOME/Library/LaunchAgents/org.xone4d.midi.plist"

echo "Installing the driver (password needed) ..."
sudo mkdir -p "$HAL" "$SUP"
sudo rm -rf "$HAL/Xone4D.driver"
sudo cp -R "$B/Xone4D.driver" "$HAL/Xone4D.driver"
sudo cp "$B/xone4d-midi" "$SUP/xone4d-midi"
sudo chown -R root:wheel "$HAL/Xone4D.driver" "$SUP"
sudo chmod -R go-w "$HAL/Xone4D.driver" "$SUP"

echo "Installing the MIDI agent for user $(id -un) ..."
mkdir -p "$HOME/Library/LaunchAgents"
launchctl bootout "gui/$(id -u)/org.xone4d.midi" 2>/dev/null || true
cp "$B/org.xone4d.midi.plist" "$AGENT"

echo "Restarting the audio server ..."
sudo killall coreaudiod
sleep 3
launchctl bootstrap "gui/$(id -u)" "$AGENT" || echo "The MIDI agent did not start (audio works without it). Try: launchctl bootstrap gui/$(id -u) $AGENT" >&2
sleep 2
echo
echo "Done. With the mixer plugged in, \"Xone:4D\" is now in System Settings > Sound and in Audio MIDI Setup."
echo "Driver status:"
"$SUP/xone4d-midi" --status || true
echo "Driver log:  log show --last 5m --predicate 'subsystem == \"org.xone4d.driver\"'"
