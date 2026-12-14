#!/bin/sh
# Builds everything into ./build (or $BUILD_DIR):
#   Xone4D.driver     the CoreAudio plug-in (HAL driver), universal: Intel and Apple silicon
#   xone4d-midi       the per-user agent that publishes the CoreMIDI ports
#   x4d_harness       the test program that loads the plug-in without installing it
#   x4d_engine_test   start/stop and restart test of the streaming engine alone
# Needs the Xcode command line tools (clang, codesign). Nothing is installed; see install.sh.
#   ARCHS="-arch x86_64" ./build.sh      build for one architecture only
#   SIGN_ID="Developer ID Application: ..." ./build.sh     sign with a real identity instead of ad hoc
#   EXTRA_CFLAGS="-g -fsanitize=address,undefined" BUILD_DIR=build-asan ARCHS="-arch x86_64" ./build.sh    test build with sanitizers
set -e
D="$(cd "$(dirname "$0")" && pwd)"
B="${BUILD_DIR:-$D/build}"
ARCHS="${ARCHS:--arch x86_64 -arch arm64}"
SIGN_ID="${SIGN_ID:--}"
CFLAGS="-std=gnu11 -O2 -Wall -Wextra -Werror -fvisibility=hidden -mmacosx-version-min=11.0 $ARCHS -I $D/src $EXTRA_CFLAGS"
ENGINE="$D/src/x4d_engine.c $D/src/x4d_usb.c $D/src/x4d_usb_lib.c $D/src/x4d_usb_host.m $D/src/xone4d_proto.c $D/src/xone4d_midi.c"

rm -rf "$B/Xone4D.driver"
mkdir -p "$B/Xone4D.driver/Contents/MacOS"
cp "$D/pkg/Info.plist" "$B/Xone4D.driver/Contents/Info.plist"
cc $CFLAGS -fobjc-arc -bundle -o "$B/Xone4D.driver/Contents/MacOS/Xone4D" "$D/src/x4d_plugin.c" "$D/src/x4d_activity.m" $ENGINE \
   -framework CoreAudio -framework CoreFoundation -framework Foundation -framework IOKit -framework IOUSBHost
cc $CFLAGS -o "$B/xone4d-midi" "$D/src/x4d_midi_agent.c" "$D/src/x4d_midi_bridge.c" \
   -framework CoreAudio -framework CoreMIDI -framework CoreFoundation
cc $CFLAGS -o "$B/x4d_harness" "$D/test/x4d_harness.c" "$D/src/x4d_midi_bridge.c" \
   -framework CoreAudio -framework CoreMIDI -framework CoreFoundation
cc $CFLAGS -fobjc-arc -o "$B/x4d_engine_test" "$D/test/x4d_engine_test.c" $ENGINE \
   -framework CoreFoundation -framework Foundation -framework IOKit -framework IOUSBHost
cp "$D/pkg/org.xone4d.midi.plist" "$B/org.xone4d.midi.plist"

# Ad hoc signature ("-"): enough for a Mac that builds or installs by hand. For distribution see README, "Signing".
if [ "$SIGN_ID" = "-" ]; then
    codesign --force --sign - "$B/Xone4D.driver" "$B/xone4d-midi"
else
    codesign --force --timestamp --options runtime --sign "$SIGN_ID" "$B/Xone4D.driver" "$B/xone4d-midi"
fi
echo "built in $B:"
lipo -info "$B/Xone4D.driver/Contents/MacOS/Xone4D" "$B/xone4d-midi"
codesign -dv "$B/Xone4D.driver" 2>&1 | grep -E 'Identifier|Signature|TeamIdentifier'
echo "test without installing:  $B/x4d_harness $B/Xone4D.driver"
