// xone4d-midi: the per-user agent that gives the Xone:4D its CoreMIDI ports.
// The audio plug-in runs inside the system's audio server and cannot reach the user's MIDI server; this small program
// runs in the user's session, reads and writes MIDI through the audio device's custom properties and publishes the
// ports. The ports exist while the mixer is plugged in.
//   xone4d-midi            run as agent (started by launchd)
//   xone4d-midi --status   print the driver's status line and leave
//   xone4d-midi --monitor  run in the foreground and print every message from the mixer
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>

#include "x4d_midi_bridge.h"

static AudioObjectID device;
static int monitor;
static dispatch_queue_t q;

static const AudioObjectPropertyAddress kMidiIn = {kX4dPropertyMidiIn, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
static const AudioObjectPropertyAddress kMidiOut = {kX4dPropertyMidiOut, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
static const AudioObjectPropertyAddress kStatus = {kX4dPropertyStatus, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
static const AudioObjectPropertyAddress kDevices = {kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};

static AudioObjectID find_device(void) {
    AudioObjectPropertyAddress a = {kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    CFStringRef uid = CFSTR(X4D_DEVICE_UID);
    AudioObjectID id = kAudioObjectUnknown;
    UInt32 size = sizeof id;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, sizeof uid, &uid, &size, &id) != noErr) return kAudioObjectUnknown;
    return id;
}

static int t_recv(void* ctx, X4dMidiWire* ev, int max) {
    (void)ctx;
    CFDataRef d = NULL;
    UInt32 size = sizeof d;
    if (!device || AudioObjectGetPropertyData(device, &kMidiIn, 0, NULL, &size, &d) != noErr || !d) return 0;
    int n = 0;
    if (CFGetTypeID(d) == CFDataGetTypeID()) {
        n = (int)(CFDataGetLength(d) / (CFIndex)sizeof(X4dMidiWire));
        if (n > max) n = max;                 // the driver never hands out more than 256
        memcpy(ev, CFDataGetBytePtr(d), (size_t)n * sizeof(X4dMidiWire));
    }
    CFRelease(d);
    for (int i = 0; i < n && monitor; i++) {
        printf("%02x", ev[i].b[0]);
        for (int k = 1; k < ev[i].len; k++) printf(" %02x", ev[i].b[k]);
        printf("\n");
    }
    if (monitor) fflush(stdout);
    return n;
}

static int t_send(void* ctx, const uint8_t* b, int n) {
    (void)ctx;
    if (!device) return 0;
    CFDataRef d = CFDataCreate(NULL, b, n);
    OSStatus rc = AudioObjectSetPropertyData(device, &kMidiOut, 0, NULL, sizeof d, &d);
    CFRelease(d);
    return rc == noErr;
}

static AudioObjectPropertyListenerBlock on_midi = ^(UInt32 n, const AudioObjectPropertyAddress* a) {
    (void)n, (void)a;
    x4d_bridge_pump();
};

// main queue: the device appeared or went away
static void rescan(void) {
    AudioObjectID now = find_device();
    if (now == device) return;
    if (device) {
        AudioObjectRemovePropertyListenerBlock(device, &kMidiIn, q, on_midi);
        x4d_bridge_stop();
        fprintf(stderr, "xone4d-midi: mixer gone, ports removed\n");
    }
    device = now;
    if (device) {
        X4dBridgeTransport t = {NULL, t_recv, t_send};
        if (x4d_bridge_start(&t)) fprintf(stderr, "xone4d-midi: could not create the MIDI ports\n");
        else fprintf(stderr, "xone4d-midi: mixer found, ports created\n");
        AudioObjectAddPropertyListenerBlock(device, &kMidiIn, q, on_midi);
        x4d_bridge_pump();
    }
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--status")) {
        AudioObjectID d = find_device();
        if (!d) {
            printf("no Xone:4D audio device (driver not installed, or the mixer is not plugged in)\n");
            return 1;
        }
        CFStringRef s = NULL;
        UInt32 size = sizeof s;
        char b[1024] = "";
        if (AudioObjectGetPropertyData(d, &kStatus, 0, NULL, &size, &s) == noErr && s) {
            CFStringGetCString(s, b, sizeof b, kCFStringEncodingUTF8);
            CFRelease(s);
        }
        printf("%s\n", b);
        return 0;
    }
    monitor = argc > 1 && !strcmp(argv[1], "--monitor");
    q = dispatch_queue_create("xone4d.midi", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
    AudioObjectAddPropertyListenerBlock(kAudioObjectSystemObject, &kDevices, dispatch_get_main_queue(), ^(UInt32 n, const AudioObjectPropertyAddress* a) {
        (void)n, (void)a;
        rescan();
    });
    rescan();
    // safety net: once a second, in case a notification got lost
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(t, ^{
        rescan();
        if (device) dispatch_async(q, ^{ x4d_bridge_pump(); });
    });
    dispatch_resume(t);
    dispatch_main();
}
