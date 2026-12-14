// An "activity" for the driver service process while the mixer is streaming.
//
// Why: the Core Audio driver service that hosts this plug-in is an XPC service of type Application. When no client
// is doing I/O on the device, macOS runs the whole process at background priority (measured: priority 4 for every
// thread, including the real-time USB thread, which is 97 while a client does I/O). The scheduler then runs the USB
// thread only about 16 times a second; the mixer, which drops capture data and plays gaps as soon as a pipe has no
// request queued for a few hundred microseconds, delivers about 8 % of its frames, MIDI is late and bunched, and the
// clock model restarts several times a second. An activity with the latency-critical option opts the process out of
// that throttling (App Nap and timer coalescing). Idle system sleep stays allowed.
#import <Foundation/Foundation.h>

static id gActivity;

void x4d_activity(int on);
void x4d_activity(int on) {                              // called from one queue only
    @autoreleasepool {
        NSProcessInfo* pi = [NSProcessInfo processInfo];
        if (on && !gActivity) {
            gActivity = [pi beginActivityWithOptions:(NSActivityUserInitiatedAllowingIdleSystemSleep | NSActivityLatencyCritical)
                                              reason:@"Xone:4D streams its USB audio and MIDI"];
        } else if (!on && gActivity) {
            [pi endActivity:gActivity];
            gActivity = nil;
        }
    }
}
