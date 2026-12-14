#!/bin/sh
# Removes the Xone:4D driver from this Mac. Run it yourself in Terminal:   ./uninstall.sh
# It asks for your password (sudo), removes the three things install.sh put there and restarts the audio server
# (all sound on the Mac stops for a second or two).
set -e
if [ "$(id -u)" = "0" ]; then
    echo "Run this as your normal user, not with sudo: it asks for the password itself." >&2
    exit 1
fi
AGENT="$HOME/Library/LaunchAgents/org.xone4d.midi.plist"
launchctl bootout "gui/$(id -u)/org.xone4d.midi" 2>/dev/null || true
rm -f "$AGENT"
echo "Removing the driver (password needed) ..."
sudo rm -rf "/Library/Audio/Plug-Ins/HAL/Xone4D.driver" "/Library/Application Support/Xone4D"
sudo killall coreaudiod
echo "Removed. Other user accounts that ran install.sh still have ~/Library/LaunchAgents/org.xone4d.midi.plist; delete it there too."
