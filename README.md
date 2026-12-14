# Xone:4D driver for macOS

A system-wide audio and MIDI driver for the Allen & Heath Xone:4D (USB 0A4A:FF4D), for which the maker's
driver no longer runs on current macOS.

- A CoreAudio plug-in (`Xone4D.driver`, an AudioServerPlugIn). It runs in user space inside the system's audio
  server. No kernel extension, no change to System Integrity Protection, no reboot.
- 8 inputs and 8 outputs (the four stereo pairs of the mixer's sound card), 24 bit, 44.1 and 48 kHz.
  The mixer's own clock is the time base.
- A small per-user agent (`xone4d-midi`) that publishes the controller as CoreMIDI ports:
  source `Xone:4D` (all controls and MIDI clock), source `Xone:4D Clock` (clock, start, stop only) and
  destination `Xone:4D` (to the mixer, for the button LEDs).

Status: version 0.1.0, early. See "What has been tested", "Known issues" and "Scope" before you rely on it.

Not affiliated with Allen & Heath or Ploytec. "Xone" is a trademark of its owner.

## Scope

- Supported device: Allen & Heath Xone:4D, USB 0A4A:FF4D, firmware 1.4.1 only. No other firmware or Ploytec device was tried.
- Tested only on an Intel Mac mini (2018), macOS 15.7.7. The arm64 slice builds but has never run.
- After `./install.sh` the driver becomes the Mac's default input and output device (macOS does this for a new
  audio device). To change it: System Settings > Sound > Output and Input, pick another device. Audio MIDI Setup
  can do the same (right-click a device > Use this device for sound output/input).
- This repo contains the macOS driver only. Hosts for PS4 and Android exist elsewhere and are not part of it.
- No ready-made binaries. The build is signed ad hoc, so other people must build from source; a distributable
  download would need an Apple Developer ID and notarisation (see "Signing").

## Requirements

- macOS 11 or later, Intel or Apple silicon (the build is universal).
- Xcode command line tools to build (`xcode-select --install`).
- Mixer firmware 1.4.1 (the only one tested). Build and install instructions follow.

## Build, test, install

    ./build.sh                                   # builds into ./build, signs ad hoc
    ./build/x4d_harness build/Xone4D.driver      # optional: test against the mixer without installing anything
    ./install.sh                                 # asks for your password; restarts the audio server
    ./uninstall.sh                               # removes everything again

`install.sh` copies the driver to `/Library/Audio/Plug-Ins/HAL/`, the agent to
`/Library/Application Support/Xone4D/`, a launch agent to `~/Library/LaunchAgents/` and restarts `coreaudiod`
(all sound on the Mac stops for a second or two). Each further user account that wants the MIDI ports needs the
launch agent in its own `~/Library/LaunchAgents/`.

After installation, plug in the mixer: "Xone:4D" appears in System Settings > Sound and in Audio MIDI Setup,
the MIDI ports in every MIDI program. Unplugging removes the device and the ports; plugging in brings them back.

## Using it

- Only one program can talk to the mixer over USB. The driver takes it as soon as it is plugged in, so other
  tools that open the mixer directly (libusb programs, other drivers) cannot run at the same time, and the driver
  cannot start while one of them holds it (it retries).
- Outputs: USB 1/2, 3/4, 5/6, 7/8 feed the mixer's channels 1 to 4 when their source selector is set to USB.
- Inputs: what the mixer sends on each pair is chosen on the mixer. On the test unit pair 7/8 carried the main mix.
  The channel names shown by the driver are the usual assignment, not something read from the mixer.
- Sample rate: choose 44.1 or 48 kHz in Audio MIDI Setup or in your audio program. A change interrupts sound for
  about 0.7 s (the mixer is set up again).
- The mixer sends MIDI clock all the time. Use the `Xone:4D Clock` port if a program should follow the tempo, and
  the `Xone:4D` port for mapping the controls.
- LEDs: send note on (velocity 127) / note off or velocity 0 on MIDI channel 16 to the `Xone:4D` destination.

### Latency

Measured on an Intel Mac mini (2018), macOS 15.7, from the driver's output to the driver's input through the
mixer (tone out on USB 7/8, mix back in on USB 7/8), in addition to the buffer of the audio program:

| USB backend | playback queue (default) | driver reports: latency in + out, safety in + out | measured round trip |
|---|---|---|---|
| IOUSBLib, real-time thread (default) | 3 x 40 frames | 16 + 120, 96 + 96 frames | 4.3 to 4.7 ms |
| IOUSBHost, fallback | 4 x 200 frames | 32 + 800, 512 + 480 frames | 18.6 to 20.2 ms |

### Tuning and troubleshooting

    /Library/Application\ Support/Xone4D/xone4d-midi --status      # one line of counters from the driver
    /Library/Application\ Support/Xone4D/xone4d-midi --monitor     # print the mixer's MIDI messages
    log show --last 5m --predicate 'subsystem == "org.xone4d.driver"'

In the status line, "mixer underruns" counts moments the mixer ran out of playback data, "late frames" audio a
program delivered too late, "input gaps" capture data that was not there in time. If underruns count up under
heavy load, make the queue deeper: edit `X4DOutTransfers` (for example 4) or `X4DOutFrames` (a multiple of 20,
for example 80) in `pkg/Info.plist`, then build and install again. `X4DUsbBackend` selects `IOUSBLib`,
`IOUSBHost` or `auto` (IOUSBLib first). For the test harness the same values can be given as environment
variables `X4D_BACKEND`, `X4D_OUT_TRANSFERS`, `X4D_OUT_FRAMES`, `X4D_IN_TRANSFERS`, `X4D_IN_BYTES`.

While no program does audio I/O, macOS may run the driver service at background priority (`ps -M -p <pid of "Core Audio
Driver (Xone4D.driver)">` shows priority 4 instead of 97 for the USB thread). The mixer then delivers only a fraction of its
frames and the clock counters ("clock resets") climb several times a second. The driver holds a latency-critical
activity while the mixer is streaming to prevent this; if the log says "the USB thread is scheduled too rarely", it did not help.

## Signing and giving the driver to other people

`build.sh` signs ad hoc. That is enough on the Mac that built it, and for anyone who builds from source.

A copy that somebody downloads is a different matter. macOS marks downloaded files as quarantined, and Gatekeeper
refuses quarantined code that is not signed with an Apple Developer ID and notarised by Apple. To hand out a
ready-made driver that installs without warnings you need:

1. Membership in the Apple Developer Program (paid, yearly).
2. A "Developer ID Application" certificate to sign the driver and the agent with hardened runtime and a time
   stamp: `SIGN_ID="Developer ID Application: Name (TEAMID)" ./build.sh`
3. A "Developer ID Installer" certificate if you ship a `.pkg` installer (the usual form for a driver).
4. Notarisation of the package or a zip of it with `xcrun notarytool submit ... --wait`, then
   `xcrun stapler staple` on the package.

Without that, other people have two options: build from source with `./build.sh` (nothing is quarantined then), or
remove the quarantine mark from a downloaded copy themselves, which means trusting whoever sent it.
None of the Developer ID steps were done or tested here; this project has no Developer ID.

## Known issues

- **Throttling while idle.** With no program doing audio I/O, macOS ran the installed driver service
  ("Core Audio Driver (Xone4D.driver)") at background priority (priority 4 for all threads, including the USB
  thread; 97 while a client does I/O). Measured on the installed driver: the counters advanced at about 8 % of
  48 kHz while idle, "clock resets" rose about 2.5 per second, mixer underruns climbed, MIDI input arrived late
  and bunched, and the engine restarted the stream a few times ("stream restarts"). With a client doing I/O the
  stream was stable (about 48 kHz, no clock resets in 27 s).
- The in-process harness never showed this (0 late frames, 0 resyncs).
- A fix is in the code (a latency-critical activity held while the mixer streams, plus a log line "the USB thread is
  scheduled too rarely"). It has **not** been verified on an installed driver. If it does not lift the clamp, the
  fallbacks are: stop streaming when no client does I/O and no MIDI port is open, or run the engine from a launchd
  agent with ProcessType Interactive.
- Starting I/O right after an idle period once produced about 0.36 s of silence (a start-up transient, one of two tries).
- Verify after installing: `ps -M -p <pid>` while nothing plays (USB thread not at 4T); `xone4d-midi --status` with
  "io clients 0" (clock resets flat, frames in rising about 48000 per second, stream restarts not growing); no
  "scheduled too rarely" line in the log.

## What has been tested and what has not

Tested with the real mixer on one Mac (Intel, macOS 15.7.7), with the plug-in loaded by the test harness in an
ordinary process, not installed:

- The plug-in interface as the audio server uses it: object model (207 property answers checked for consistency),
  start/stop, device clock, reading input and writing output, sample rate change.
- 48 kHz and 44.1 kHz, both USB backends: full rate, no USB transfer errors, no gaps; a 1 kHz tone played on
  USB 7/8 came back on input 7/8 with 100.0 % of the signal power in the tone (no drop-outs or repeats).
  The same with the tone on outputs 1/2 and 3/4 once the mixer routed those channels to the mix.
- Device clock from the driver's time stamps: 48003 frames/s and 44103 frames/s, time stamps within 60 us of a line.
- MIDI in (clock at 51.2 messages/s = 128.0 BPM on the test unit), MIDI out (bytes sent to the mixer), and the
  CoreMIDI ports as seen by a second MIDI client.
- Six 20 s runs: no underruns. In one earlier run one mixer underrun occurred a few seconds after a sample rate
  change, with a click on the mix.
- The streaming engine alone (`build/x4d_engine_test`): repeated start and stop, a client that keeps doing I/O
  while the engine stops and starts, a second program that finds the mixer busy, a build that looks for a mixer
  that is not there, and the restart after the system took all USB requests back (what a sleep does to them): the
  stream came back by itself in 23 of 23 tries, with one restart each. (Before a retry of the first setup request
  was added, one of three tries failed there with a stalled request.)
- The harness and the engine test also ran in builds with the address and undefined-behaviour sanitizers, without
  a report, and the start/stop cycles without a memory leak.

Not tested:

- **The installed driver in long use.** It loads and runs installed (see Known issues). The audio server runs plug-ins in a
  sandbox as a different user. According to Apple's `AudioServerPlugIn.h` a plug-in may open standard IOKit
  objects, and user-client classes can be listed in `AudioServerPlugIn_IOKitUserClients` in `Info.plist`; the four
  USB user-client classes this driver uses are listed there, and at least one commercial USB audio driver works
  the same way. Whether macOS grants this driver the access, and whether its real-time USB thread keeps its
  timing there, shows only on first installation. If the device does not appear, the log command above says why.
- Unplugging and plugging in the mixer while the driver runs (the code is there; the cable was not pulled).
- A real sleep and wake. The driver checks every two seconds that audio still arrives and restarts the stream if
  not; after three failed restarts it removes the device and looks for the mixer again. Only the simulated case
  above was run.
- Apple silicon. The arm64 half builds; it has not been run.
- macOS versions other than 15.7.
- The agent as a launch agent, and MIDI through the installed driver's properties (the same bridge code ran in the
  harness with a direct connection).
- Input pairs 1/2, 3/4, 5/6 with signal (they were silent on the test unit), the fifth stereo pair that the USB
  format has room for (not offered), long sessions.
- A Developer ID signed and notarised build.

## How it works

- `src/xone4d_proto.c`, `src/xone4d_midi.c`: the mixer's USB format (Ploytec): handshake, packing of the samples,
  MIDI bytes inside the audio packets.
- `src/x4d_usb*.c/.m`: USB access through IOKit (IOUSBLib with a real-time thread; IOUSBHost.framework as
  fallback). No third-party library.
- `src/x4d_engine.c`: streaming, device clock (a delay-locked loop over the arrival times of capture data),
  ring buffers, recovery when the stream stops, MIDI queues.
- `src/x4d_plugin.c`: the CoreAudio plug-in. MIDI passes through three custom properties of the audio device
  (`x4mi`, `x4mo`, `x4st`), because the plug-in runs system-wide and cannot reach a user's MIDI server.
- `src/x4d_midi_agent.c`, `src/x4d_midi_bridge.c`: the agent that turns those properties into CoreMIDI ports.
- `test/x4d_harness.c`: the test program. `./build/x4d_harness` without arguments lists its options
  (`--coremidi`, `--led`, `--out`, `--buffer`, `--level`, `--verbose`).

## Licence

MIT, see `LICENSE`. The protocol knowledge comes from the Ozzy project by Marcel Bierling
(https://github.com/mischa85/Ozzy, MIT), whose copyright notice is kept there. This driver is a rewrite, not a copy.
Not affiliated with Allen & Heath or Ploytec.
