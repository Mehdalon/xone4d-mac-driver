// Test harness: loads Xone4D.driver into this process (nothing is installed, the audio server is not involved), plays
// the role of the HAL and drives the plug-in against the real mixer.
//
//   x4d_harness <path to Xone4D.driver> [options]
//     --seconds N      length of each I/O run (default 8)
//     --buffer N       I/O buffer in frames (default 256)
//     --out N          first channel (1, 3, 5 or 7) of the output pair that gets the test tone (default 1)
//     --level X        tone amplitude 0..0.25 (default 0.03 = -30 dBFS; 0 = silence)
//     --no-rate        do not switch to the other sample rate and back
//     --led            send one note on / off to the mixer (lights the first lit button for half a second)
//     --coremidi       also create the CoreMIDI ports in this process and check them
//     --verbose        driver log on the terminal
//
// What is checked: the object model (every property the HAL asks for), device clock (zero time stamps), capture and
// playback through DoIOOperation, the counters of the driver (late frames, gaps, restarts), sample rate change,
// MIDI in through the custom property. Exit code 0 = every check passed.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/x4d_midi_bridge.h"
#include "../src/x4d_shared.h"

enum { kPlugIn = kAudioObjectPlugInObject, CH = 8 };

static AudioServerPlugInDriverRef drv;
static AudioObjectID dev, stream_in, stream_out;
static CFMutableDictionaryRef storage;
static _Atomic int midi_notes, list_notes, pending_rate, bridge_on;
static int fails, checks;
static double tps;

#define A(sel, scope) &(AudioObjectPropertyAddress){sel, scope, kAudioObjectPropertyElementMain}
#define GLOBAL kAudioObjectPropertyScopeGlobal

static void check(int ok, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int ok, const char* fmt, ...) {
    char b[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", b);
    checks++;
    if (!ok) fails++;
}

// ---- the host side of the plug-in interface -----------------------------------------------------------------------

static OSStatus h_changed(AudioServerPlugInHostRef h, AudioObjectID obj, UInt32 n, const AudioObjectPropertyAddress* a) {
    (void)h;
    for (UInt32 i = 0; i < n; i++) {
        if (obj == kPlugIn && a[i].mSelector == kAudioPlugInPropertyDeviceList) atomic_fetch_add(&list_notes, 1);
        if (a[i].mSelector == kX4dPropertyMidiIn) {
            atomic_fetch_add(&midi_notes, 1);
            if (atomic_load(&bridge_on)) x4d_bridge_pump();
        }
    }
    return 0;
}
static OSStatus h_copy(AudioServerPlugInHostRef h, CFStringRef key, CFPropertyListRef* out) {
    (void)h;
    CFPropertyListRef v = CFDictionaryGetValue(storage, key);
    if (!v) return kAudioHardwareUnknownPropertyError;
    *out = CFRetain(v);
    return 0;
}
static OSStatus h_write(AudioServerPlugInHostRef h, CFStringRef key, CFPropertyListRef v) {
    (void)h;
    CFDictionarySetValue(storage, key, v);
    return 0;
}
static OSStatus h_delete(AudioServerPlugInHostRef h, CFStringRef key) {
    (void)h;
    CFDictionaryRemoveValue(storage, key);
    return 0;
}
static OSStatus h_request(AudioServerPlugInHostRef h, AudioObjectID d, UInt64 action, void* info) {
    (void)h, (void)d, (void)info;
    atomic_store(&pending_rate, (int)action);          // performed by the main flow, with I/O stopped, as the HAL does
    return 0;
}
static const AudioServerPlugInHostInterface host = {h_changed, h_copy, h_write, h_delete, h_request};

// ---- property helpers ---------------------------------------------------------------------------------------------

static OSStatus getp(AudioObjectID o, const AudioObjectPropertyAddress* a, UInt32 max, UInt32* size, void* out) {
    return (*drv)->GetPropertyData(drv, o, 0, a, 0, NULL, max, size, out);
}
static UInt32 get_u32(AudioObjectID o, AudioObjectPropertySelector s, AudioObjectPropertyScope scope) {
    UInt32 v = 0, size = 0;
    getp(o, A(s, scope), sizeof v, &size, &v);
    return v;
}
static double get_f64(AudioObjectID o, AudioObjectPropertySelector s) {
    Float64 v = 0;
    UInt32 size = 0;
    getp(o, A(s, GLOBAL), sizeof v, &size, &v);
    return v;
}
static void get_str(AudioObjectID o, const AudioObjectPropertyAddress* a, char* b, size_t n) {
    CFStringRef s = NULL;
    UInt32 size = 0;
    b[0] = 0;
    if (getp(o, a, sizeof s, &size, &s) == 0 && s) {
        CFStringGetCString(s, b, (CFIndex)n, kCFStringEncodingUTF8);
        CFRelease(s);
    }
}
static const char* fourcc(UInt32 v, char b[5]) {
    for (int i = 0; i < 4; i++) {
        char c = (char)(v >> (24 - 8 * i));
        b[i] = c >= 32 && c < 127 ? c : '?';
    }
    b[4] = 0;
    return b;
}

// every selector the HAL is known to ask for: where the plug-in says it has the property, size and data must agree
static void audit(AudioObjectID o, const char* name) {
    static const AudioObjectPropertySelector sel[] = {
        kAudioObjectPropertyBaseClass, kAudioObjectPropertyClass, kAudioObjectPropertyOwner, kAudioObjectPropertyName, kAudioObjectPropertyModelName,
        kAudioObjectPropertyManufacturer, kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyFirmwareVersion, kAudioObjectPropertyControlList,
        kAudioObjectPropertyCustomPropertyInfoList, kAudioPlugInPropertyDeviceList, kAudioPlugInPropertyBoxList, kAudioPlugInPropertyClockDeviceList,
        kAudioPlugInPropertyResourceBundle, kAudioDevicePropertyDeviceUID, kAudioDevicePropertyModelUID, kAudioDevicePropertyTransportType,
        kAudioDevicePropertyRelatedDevices, kAudioDevicePropertyClockDomain, kAudioDevicePropertyDeviceIsAlive, kAudioDevicePropertyDeviceIsRunning,
        kAudioDevicePropertyDeviceCanBeDefaultDevice, kAudioDevicePropertyDeviceCanBeDefaultSystemDevice, kAudioDevicePropertyLatency,
        kAudioDevicePropertyStreams, kAudioDevicePropertySafetyOffset, kAudioDevicePropertyNominalSampleRate, kAudioDevicePropertyAvailableNominalSampleRates,
        kAudioDevicePropertyIsHidden, kAudioDevicePropertyPreferredChannelsForStereo, kAudioDevicePropertyPreferredChannelLayout,
        kAudioDevicePropertyZeroTimeStampPeriod, kAudioDevicePropertyIcon, kAudioStreamPropertyIsActive, kAudioStreamPropertyDirection,
        kAudioStreamPropertyTerminalType, kAudioStreamPropertyStartingChannel, kAudioStreamPropertyLatency, kAudioStreamPropertyVirtualFormat,
        kAudioStreamPropertyPhysicalFormat, kAudioStreamPropertyAvailableVirtualFormats, kAudioStreamPropertyAvailablePhysicalFormats, kX4dPropertyStatus};
    static const AudioObjectPropertyScope scopes[] = {kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyScopeInput, kAudioObjectPropertyScopeOutput};
    int have = 0, bad = 0;
    char c[5];
    for (size_t i = 0; i < sizeof sel / sizeof sel[0]; i++)
        for (int k = 0; k < 3; k++) {
            const AudioObjectPropertyAddress* a = A(sel[i], scopes[k]);
            if (!(*drv)->HasProperty(drv, o, 0, a)) continue;
            have++;
            UInt32 size = 0, got = 0;
            Boolean settable = 0;
            OSStatus r1 = (*drv)->GetPropertyDataSize(drv, o, 0, a, 0, NULL, &size), r3 = (*drv)->IsPropertySettable(drv, o, 0, a, &settable);
            void* buf = calloc(1, size + 16);
            OSStatus r2 = getp(o, a, size, &got, buf);
            if (r1 || r2 || r3 || got != size) {
                bad++;
                printf("        %s '%s': size rc %d, data rc %d, settable rc %d, size %u, got %u\n", name, fourcc(sel[i], c), (int)r1, (int)r2, (int)r3, (unsigned)size, (unsigned)got);
            }
            int is_cf = sel[i] == kAudioObjectPropertyName || sel[i] == kAudioObjectPropertyModelName || sel[i] == kAudioObjectPropertyManufacturer ||
                        sel[i] == kAudioObjectPropertyFirmwareVersion || sel[i] == kAudioPlugInPropertyResourceBundle || sel[i] == kAudioDevicePropertyDeviceUID ||
                        sel[i] == kAudioDevicePropertyModelUID || sel[i] == kX4dPropertyStatus;
            if (is_cf && !r2 && *(CFTypeRef*)buf) CFRelease(*(CFTypeRef*)buf);
            free(buf);
        }
    check(have > 5 && !bad, "%s: %d properties answered, %d inconsistent", name, have, bad);
    check(!(*drv)->HasProperty(drv, o, 0, A('zzzz', GLOBAL)), "%s: unknown property refused", name);
}

// ---- the I/O thread: what the HAL does every cycle -------------------------------------------------------------------

typedef struct {
    int seconds, buffer, out_first;
    double level, rate;
    // results
    _Atomic int done;
    int cycles, zts_count, stop_rc;
    double zts_rate, zts_max_dev_us, wake_late_max_us;
    double in_peak[CH], tone_level[CH], tone_purity[CH];
    long first_in_over[CH];        // sample time of the first capture frame above the threshold, -1 = none
    long tone_start;               // sample time at which the tone starts
} Run;

static void* io_thread(void* arg) {
    Run* r = arg;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ms = 1e6 * tb.denom / tb.numer;
    thread_time_constraint_policy_data_t pol = {(uint32_t)(r->buffer / r->rate * 1000 * ms), (uint32_t)(0.5 * ms), (uint32_t)(1.5 * ms), 1};
    thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);

    int N = r->buffer;
    UInt32 s_in = get_u32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput), s_out = get_u32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput);
    float* in = calloc((size_t)N * CH, sizeof(float));
    float* out = calloc((size_t)N * CH, sizeof(float));
    double freq = 1000.0, phase = 0, w = 2 * M_PI * freq / r->rate;
    double gre[CH] = {0}, gim[CH] = {0}, energy[CH] = {0};
    long analysed = 0;
    for (int c = 0; c < CH; c++) r->first_in_over[c] = -1;
    r->tone_start = (long)(1.0 * r->rate) / N * N;                   // one second of silence first
    long tone_end = (long)((r->seconds - 0.5) * r->rate);

    Float64 zs = 0, first_zs = 0, last_zs = -1;
    UInt64 zh = 0, seed = 0, first_zh = 0, last_zh = 0;
    (*drv)->GetZeroTimeStamp(drv, dev, 0, &zs, &zh, &seed);
    double tpf = tps / r->rate;                                      // host ticks per frame; refined from the time stamps
    Float64 anchor_s = zs;
    UInt64 anchor_h = zh;
    // deviations of the time stamps from the line through the first and the last one
    enum { MAXZ = 4096 };
    static Float64 z_s[MAXZ];
    static UInt64 z_h[MAXZ];
    int nz = 0;

    long total = (long)(r->seconds * r->rate);
    for (long pos = N; pos < total; pos += N) {                      // pos: the sample position of this wake-up
        UInt64 wake = anchor_h + (UInt64)((pos - anchor_s) * tpf);
        mach_wait_until(wake);
        UInt64 now = mach_absolute_time();
        double late = (double)(now - wake) / tps * 1e6;
        if (late > r->wake_late_max_us) r->wake_late_max_us = late;
        (*drv)->GetZeroTimeStamp(drv, dev, 0, &zs, &zh, &seed);
        if (zs != last_zs) {
            if (last_zs >= 0 && zs > last_zs) tpf = 0.9 * tpf + 0.1 * (double)(zh - last_zh) / (zs - last_zs);
            if (nz == 0) first_zs = zs, first_zh = zh;
            if (nz < MAXZ) z_s[nz] = zs, z_h[nz] = zh, nz++;
            last_zs = zs, last_zh = zh;
            anchor_s = zs, anchor_h = zh;
        }
        AudioServerPlugInIOCycleInfo ci;
        memset(&ci, 0, sizeof ci);
        ci.mIOCycleCounter = (UInt64)(pos / N);
        ci.mNominalIOBufferFrameSize = (UInt32)N;
        ci.mCurrentTime.mSampleTime = (Float64)pos;
        ci.mCurrentTime.mHostTime = now;
        ci.mInputTime.mSampleTime = (Float64)(pos - N - (long)s_in);
        ci.mOutputTime.mSampleTime = (Float64)(pos + (long)s_out);
        ci.mMainHostTicksPerFrame = tpf;

        if (ci.mInputTime.mSampleTime >= 0) {
            (*drv)->BeginIOOperation(drv, dev, 0, kAudioServerPlugInIOOperationReadInput, (UInt32)N, &ci);
            (*drv)->DoIOOperation(drv, dev, stream_in, 0, kAudioServerPlugInIOOperationReadInput, (UInt32)N, &ci, in, NULL);
            (*drv)->EndIOOperation(drv, dev, 0, kAudioServerPlugInIOOperationReadInput, (UInt32)N, &ci);
            long t0 = (long)ci.mInputTime.mSampleTime;
            for (int i = 0; i < N; i++) {
                long t = t0 + i;
                // analysis window: from half a second after the tone started to its end
                int win = t >= r->tone_start + (long)(0.5 * r->rate) && t < tone_end;
                double cs = cos(w * (double)t), sn = sin(w * (double)t);
                for (int c = 0; c < CH; c++) {
                    double v = in[i * CH + c];
                    if (fabs(v) > r->in_peak[c]) r->in_peak[c] = fabs(v);
                    if (r->first_in_over[c] < 0 && t >= r->tone_start && fabs(v) > 0.25 * r->level && r->level > 0) r->first_in_over[c] = t;
                    if (win) gre[c] += v * cs, gim[c] += v * sn, energy[c] += v * v;
                }
                analysed += win;
            }
        }
        long o0 = (long)ci.mOutputTime.mSampleTime;
        memset(out, 0, (size_t)N * CH * sizeof(float));
        for (int i = 0; i < N; i++) {
            long t = o0 + i;
            if (t < r->tone_start || t >= tone_end) continue;
            float v = (float)(r->level * sin(phase));
            phase += w;
            out[i * CH + r->out_first - 1] = out[i * CH + r->out_first] = v;
        }
        (*drv)->BeginIOOperation(drv, dev, 0, kAudioServerPlugInIOOperationWriteMix, (UInt32)N, &ci);
        (*drv)->DoIOOperation(drv, dev, stream_out, 0, kAudioServerPlugInIOOperationWriteMix, (UInt32)N, &ci, out, NULL);
        (*drv)->EndIOOperation(drv, dev, 0, kAudioServerPlugInIOOperationWriteMix, (UInt32)N, &ci);
        r->cycles++;
    }
    r->stop_rc = (*drv)->StopIO(drv, dev, 1);          // at once: the driver counts frames that a running client fails to write
    atomic_store(&r->done, 1);
    r->zts_count = nz;
    if (nz > 2) {
        double slope = (double)(z_h[nz - 1] - first_zh) / (z_s[nz - 1] - first_zs);
        r->zts_rate = tps / slope;
        for (int i = 0; i < nz; i++) {
            double d = ((double)(z_h[i] - first_zh) - (z_s[i] - first_zs) * slope) / tps * 1e6;
            if (fabs(d) > r->zts_max_dev_us) r->zts_max_dev_us = fabs(d);
        }
    }
    for (int c = 0; c < CH; c++) {
        if (!analysed) continue;
        double a2 = (gre[c] * gre[c] + gim[c] * gim[c]) / ((double)analysed * analysed) * 4;      // amplitude^2 of the 1 kHz component
        r->tone_level[c] = sqrt(a2);
        double total_p = energy[c] / analysed, tone_p = a2 / 2;
        r->tone_purity[c] = total_p > 1e-12 ? tone_p / total_p : 0;
    }
    free(in);
    free(out);
    return NULL;
}

static void status_line(char* b, size_t n) { get_str(dev, A(kX4dPropertyStatus, GLOBAL), b, n); }
static unsigned stat_num(const char* status, const char* key) {
    const char* p = strstr(status, key);
    return p ? (unsigned)strtoul(p + strlen(key), NULL, 10) : 0;
}

static int drain_midi(int* clocks) {
    CFDataRef d = NULL;
    UInt32 size = 0;
    int n = 0;
    if (getp(dev, A(kX4dPropertyMidiIn, GLOBAL), sizeof d, &size, &d) || !d) return 0;
    const X4dMidiWire* w = (const X4dMidiWire*)CFDataGetBytePtr(d);
    n = (int)(CFDataGetLength(d) / (CFIndex)sizeof *w);
    for (int i = 0; i < n; i++) {
        if (w[i].b[0] == 0xF8) (*clocks)++;
        else if (w[i].b[0] < 0xF8) printf("        midi %02x %02x %02x\n", w[i].b[0], w[i].b[1], w[i].b[2]);
    }
    CFRelease(d);
    return n;
}

static int send_midi(const uint8_t* b, int n) {
    CFDataRef d = CFDataCreate(NULL, b, n);
    OSStatus rc = (*drv)->SetPropertyData(drv, dev, 0, A(kX4dPropertyMidiOut, GLOBAL), 0, NULL, sizeof d, &d);
    CFRelease(d);
    return rc == 0;
}

// one I/O run at the current rate, with its checks
static void io_run(Run* r, int midi_direct) {
    memset(&r->done, 0, sizeof *r - offsetof(Run, done));
    r->rate = get_f64(dev, kAudioDevicePropertyNominalSampleRate);
    char before[1024], after[1024];
    status_line(before, sizeof before);
    printf("I/O run: %d s at %.0f Hz, buffer %d frames, tone on outputs %d/%d at %.3f\n", r->seconds, r->rate, r->buffer, r->out_first, r->out_first + 1, r->level);
    check((*drv)->AddDeviceClient(drv, dev, &(AudioServerPlugInClientInfo){1, getpid(), true, NULL}) == 0, "AddDeviceClient");
    check((*drv)->StartIO(drv, dev, 1) == 0, "StartIO");
    check(get_u32(dev, kAudioDevicePropertyDeviceIsRunning, GLOBAL) == 1, "device reports running");
    pthread_t t;
    pthread_create(&t, NULL, io_thread, r);
    int msgs = 0, clocks = 0;
    while (!atomic_load(&r->done)) {
        usleep(20000);
        if (midi_direct) msgs += drain_midi(&clocks);
    }
    pthread_join(t, NULL);
    check(r->stop_rc == 0, "StopIO");
    (*drv)->RemoveDeviceClient(drv, dev, &(AudioServerPlugInClientInfo){1, getpid(), true, NULL});
    status_line(after, sizeof after);

    printf("        cycles %d, zero time stamps %d, worst wake-up of this harness %.0f us late\n", r->cycles, r->zts_count, r->wake_late_max_us);
    check(r->zts_count > 2 && fabs(r->zts_rate - r->rate) < r->rate * 0.0005, "device clock: %.2f frames/s from the zero time stamps (nominal %.0f)", r->zts_rate, r->rate);
    check(r->zts_max_dev_us < 500, "zero time stamps lie on a line: worst deviation %.0f us", r->zts_max_dev_us);
    unsigned late = stat_num(after, "late frames ") - stat_num(before, "late frames "), gaps = stat_num(after, "input gaps ") - stat_num(before, "input gaps "),
             resync = stat_num(after, "resyncs ") - stat_num(before, "resyncs "), under = stat_num(after, "mixer underruns ") - stat_num(before, "mixer underruns "),
             restarts = stat_num(after, "stream restarts ") - stat_num(before, "stream restarts "), creset = stat_num(after, "clock resets ") - stat_num(before, "clock resets ");
    check(late == 0, "playback: %u frames were not written in time by the client", late);
    check(gaps == 0, "capture: %u frames were read before they had arrived", gaps);
    check(resync == 0 && under == 0, "playback position: %u resyncs, %u mixer underruns", resync, under);
    check(restarts == 0 && creset == 0, "stream: %u restarts, %u clock resets", restarts, creset);
    check(strstr(after, "transfer errors in 0 out 0") != NULL, "no USB transfer errors");
    printf("        input  ch:      1      2      3      4      5      6      7      8\n        peak      ");
    for (int c = 0; c < CH; c++) printf(" %6.4f", r->in_peak[c]);
    printf("\n        1 kHz     ");
    for (int c = 0; c < CH; c++) printf(" %6.4f", r->tone_level[c]);
    printf("\n        purity    ");
    for (int c = 0; c < CH; c++) printf(" %6.3f", r->tone_purity[c]);
    printf("\n");
    int best = -1;
    for (int c = 0; c < CH; c++)
        if (r->tone_level[c] > 0.1 * r->level && (best < 0 || r->tone_level[c] > r->tone_level[best])) best = c;
    if (r->level > 0 && best >= 0) {
        // the tone came back through the mixer: check that it is one clean sine and measure the way round
        check(r->tone_purity[best] > 0.98, "loopback on input %d: %.1f %% of the signal power is the 1 kHz tone (no drop-outs, no repeats)", best + 1, 100 * r->tone_purity[best]);
        long rt = r->first_in_over[best] - r->tone_start;
        UInt32 lat = get_u32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput) + get_u32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput);
        printf("        round trip output %d -> input %d: %ld frames = %.1f ms beyond the time stamps (driver reports %u frames; the rest is the mixer)\n", r->out_first, best + 1, rt,
               rt * 1000.0 / r->rate, (unsigned)lat);
        check(rt > 0 && rt < 0.03 * r->rate, "round trip latency plausible");
    } else if (r->level > 0) printf("        note  the tone did not come back on any input (depends on the mixer's routing); loopback checks skipped\n");
    if (midi_direct) {
        printf("        midi: %d messages (%d clock), %d change notifications\n", msgs, clocks, atomic_load(&midi_notes));
        check(msgs > 0, "MIDI in arrives through the custom property (the 4D sends clock all the time)");
    }
}

// plays the HAL after RequestDeviceConfigurationChange
static int perform_pending(void) {
    for (int i = 0; i < 100 && !atomic_load(&pending_rate); i++) usleep(10000);
    int rate = atomic_exchange(&pending_rate, 0);
    if (!rate) return -1;
    return (int)(*drv)->PerformDeviceConfigurationChange(drv, dev, (UInt64)rate, NULL);
}

static void set_rate(double rate) {
    Float64 r = rate;
    uint64_t t0 = mach_absolute_time();
    OSStatus a = (*drv)->SetPropertyData(drv, dev, 0, A(kAudioDevicePropertyNominalSampleRate, GLOBAL), 0, NULL, sizeof r, &r);
    int b = perform_pending();
    check(a == 0 && b == 0 && get_f64(dev, kAudioDevicePropertyNominalSampleRate) == rate, "sample rate change to %.0f Hz (set %d, perform %d, %.0f ms)", rate, (int)a, b,
          (double)(mach_absolute_time() - t0) / tps * 1000);
}

// ---- CoreMIDI check ----------------------------------------------------------------------------------------------------

static int b_recv(void* c, X4dMidiWire* ev, int max) {
    (void)c;
    CFDataRef d = NULL;
    UInt32 size = 0;
    if (getp(dev, A(kX4dPropertyMidiIn, GLOBAL), sizeof d, &size, &d) || !d) return 0;
    int n = (int)(CFDataGetLength(d) / (CFIndex)sizeof *ev);
    if (n > max) n = max;
    memcpy(ev, CFDataGetBytePtr(d), (size_t)n * sizeof *ev);
    CFRelease(d);
    return n;
}
static int b_send(void* c, const uint8_t* b, int n) { (void)c; return send_midi(b, n); }

static _Atomic int cm_all, cm_clock;
static _Atomic uint64_t cm_first, cm_last;

static MIDIEndpointRef find_endpoint(int source, const char* name) {
    ItemCount n = source ? MIDIGetNumberOfSources() : MIDIGetNumberOfDestinations();
    for (ItemCount i = 0; i < n; i++) {
        MIDIEndpointRef e = source ? MIDIGetSource(i) : MIDIGetDestination(i);
        CFStringRef s = NULL;
        char b[128] = "";
        if (MIDIObjectGetStringProperty(e, kMIDIPropertyName, &s) == noErr && s) {
            CFStringGetCString(s, b, sizeof b, kCFStringEncodingUTF8);
            CFRelease(s);
        }
        if (!strcmp(b, name)) return e;
    }
    return 0;
}

static void coremidi_test(int led) {
    printf("CoreMIDI ports (created in this process, as the xone4d-midi agent does after installation)\n");
    X4dBridgeTransport t = {NULL, b_recv, b_send};
    check(x4d_bridge_start(&t) == 0, "ports created");
    atomic_store(&bridge_on, 1);
    usleep(300000);
    MIDIEndpointRef s_all = find_endpoint(1, "Xone:4D"), s_clk = find_endpoint(1, "Xone:4D Clock"), d = find_endpoint(0, "Xone:4D");
    check(s_all && s_clk && d, "sources \"Xone:4D\", \"Xone:4D Clock\" and destination \"Xone:4D\" are visible to MIDI clients");
    MIDIClientRef c = 0;
    MIDIPortRef pa = 0, pc = 0, po = 0;
    MIDIClientCreate(CFSTR("x4d harness"), NULL, NULL, &c);
    MIDIInputPortCreateWithBlock(c, CFSTR("all"), &pa, ^(const MIDIPacketList* l, void* ref) {
        (void)ref;
        const MIDIPacket* p = &l->packet[0];
        for (UInt32 i = 0; i < l->numPackets; i++, p = MIDIPacketNext(p)) {
            if (!atomic_load(&cm_first)) atomic_store(&cm_first, p->timeStamp);
            atomic_store(&cm_last, p->timeStamp);
            atomic_fetch_add(&cm_all, 1);
        }
    });
    MIDIInputPortCreateWithBlock(c, CFSTR("clock"), &pc, ^(const MIDIPacketList* l, void* ref) {
        (void)ref;
        atomic_fetch_add(&cm_clock, (int)l->numPackets);
    });
    MIDIOutputPortCreate(c, CFSTR("out"), &po);
    if (s_all) MIDIPortConnectSource(pa, s_all, NULL);
    if (s_clk) MIDIPortConnectSource(pc, s_clk, NULL);
    char before[1024], after[1024];
    status_line(before, sizeof before);
    sleep(3);
    int n = atomic_load(&cm_all), k = atomic_load(&cm_clock);
    double span = (double)(atomic_load(&cm_last) - atomic_load(&cm_first)) / tps;
    check(n > 0, "a MIDI client receives the mixer's messages: %d in 3 s on \"Xone:4D\", %d on \"Xone:4D Clock\"", n, k);
    if (k > 10 && span > 0) printf("        clock: %.2f messages/s by their time stamps = %.2f BPM\n", (n - 1) / span, (n - 1) / span * 60 / 24);
    if (d) {
        // note on / off on channel 16 for the first lit button (note 50). Without --led: velocity 0 both times (LED stays off).
        Byte buf[64];
        MIDIPacketList* l = (MIDIPacketList*)buf;
        Byte on[3] = {0x9F, 50, (Byte)(led ? 0x7F : 0x00)}, off[3] = {0x9F, 50, 0x00};
        MIDIPacket* p = MIDIPacketListInit(l);
        MIDIPacketListAdd(l, sizeof buf, p, 0, 3, on);
        MIDISend(po, d, l);
        usleep(500000);
        p = MIDIPacketListInit(l);
        MIDIPacketListAdd(l, sizeof buf, p, 0, 3, off);
        MIDISend(po, d, l);
        usleep(300000);
        status_line(after, sizeof after);
        const char* key = ") out ";
        unsigned sent = stat_num(after, key) - stat_num(before, key);
        check(sent == 6, "6 bytes sent to the destination went out to the mixer inside the audio packets (%u counted)%s", sent, led ? "; the first lit button should have flashed" : "");
    }
    atomic_store(&bridge_on, 0);
    MIDIClientDispose(c);
    x4d_bridge_stop();
    usleep(200000);
    check(!find_endpoint(1, "Xone:4D"), "ports removed again");
}

// ---- main --------------------------------------------------------------------------------------------------------------

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <path to Xone4D.driver> [--seconds N] [--buffer N] [--out 1|3|5|7] [--level X] [--no-rate] [--led] [--coremidi] [--verbose]\n", argv[0]);
        return 2;
    }
    Run run = {.seconds = 8, .buffer = 256, .out_first = 1, .level = 0.03};
    int no_rate = 0, led = 0, coremidi = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--seconds") && i + 1 < argc) run.seconds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--buffer") && i + 1 < argc) run.buffer = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) run.out_first = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--level") && i + 1 < argc) run.level = atof(argv[++i]);
        else if (!strcmp(argv[i], "--no-rate")) no_rate = 1;
        else if (!strcmp(argv[i], "--led")) led = 1;
        else if (!strcmp(argv[i], "--coremidi")) coremidi = 1;
        else if (!strcmp(argv[i], "--verbose")) setenv("X4D_LOG_STDERR", "1", 1);
        else {
            fprintf(stderr, "unknown option %s\n", argv[i]);
            return 2;
        }
    }
    if (run.seconds < 3 || run.buffer < 16 || run.buffer > 4096 || run.level < 0 || run.level > 0.25 || run.out_first < 1 || run.out_first > 7 || !(run.out_first & 1)) {
        fprintf(stderr, "option out of range\n");
        return 2;
    }
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    tps = 1e9 * tb.denom / tb.numer;
    storage = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    printf("Loading %s\n", argv[1]);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8*)argv[1], (CFIndex)strlen(argv[1]), true);
    CFPlugInRef plug = CFPlugInCreate(NULL, url);
    CFArrayRef factories = plug ? CFPlugInFindFactoriesForPlugInTypeInPlugIn(kAudioServerPlugInTypeUUID, plug) : NULL;
    check(factories && CFArrayGetCount(factories) == 1, "the bundle declares one factory for the AudioServerPlugIn type");
    if (!factories || CFArrayGetCount(factories) < 1) return 1;
    IUnknownVTbl** unk = CFPlugInInstanceCreate(NULL, CFArrayGetValueAtIndex(factories, 0), kAudioServerPlugInTypeUUID);
    check(unk != NULL, "the factory returns an instance");
    if (!unk) return 1;
    HRESULT hr = (*unk)->QueryInterface(unk, CFUUIDGetUUIDBytes(kAudioServerPlugInDriverInterfaceUUID), (LPVOID*)&drv);
    (*unk)->Release(unk);
    check(hr == 0 && drv, "QueryInterface for the driver interface");
    if (!drv) return 1;
    check((*drv)->Initialize(drv, &host) == 0, "Initialize");

    printf("Waiting for the mixer (handshake takes about a second)\n");
    UInt32 size = 0;
    for (int i = 0; i < 150 && !dev; i++) {
        AudioObjectID id = 0;
        if (getp(kPlugIn, A(kAudioPlugInPropertyDeviceList, GLOBAL), sizeof id, &size, &id) == 0 && size == sizeof id) dev = id;
        else usleep(100000);
    }
    check(dev != 0, "the plug-in publishes a device");
    if (!dev) {
        printf("No device: is the Xone:4D plugged in and switched on, and is no other program using it? Run again with --verbose.\n");
        return 1;
    }
    check(atomic_load(&list_notes) > 0, "the host was told that the device list changed");
    getp(dev, A(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeInput), sizeof stream_in, &size, &stream_in);
    getp(dev, A(kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput), sizeof stream_out, &size, &stream_out);

    printf("Object model\n");
    audit(kPlugIn, "plug-in");
    audit(dev, "device");
    audit(stream_in, "input stream");
    audit(stream_out, "output stream");
    char name[128], uid[128], st[1024];
    get_str(dev, A(kAudioObjectPropertyName, GLOBAL), name, sizeof name);
    get_str(dev, A(kAudioDevicePropertyDeviceUID, GLOBAL), uid, sizeof uid);
    AudioObjectID translated = 0;
    CFStringRef cfuid = CFSTR(X4D_DEVICE_UID);
    (*drv)->GetPropertyData(drv, kPlugIn, 0, A(kAudioPlugInPropertyTranslateUIDToDevice, GLOBAL), sizeof cfuid, &cfuid, sizeof translated, &size, &translated);
    check(translated == dev, "UID \"%s\" translates to the device \"%s\"", uid, name);
    AudioStreamBasicDescription f;
    getp(stream_in, A(kAudioStreamPropertyVirtualFormat, GLOBAL), sizeof f, &size, &f);
    check(f.mChannelsPerFrame == CH && f.mBitsPerChannel == 32 && (f.mFormatFlags & kAudioFormatFlagIsFloat), "input stream: %u channels, 32 bit float, %.0f Hz", (unsigned)f.mChannelsPerFrame, f.mSampleRate);
    getp(stream_out, A(kAudioStreamPropertyVirtualFormat, GLOBAL), sizeof f, &size, &f);
    check(f.mChannelsPerFrame == CH && f.mBitsPerChannel == 32, "output stream: %u channels, 32 bit float, %.0f Hz", (unsigned)f.mChannelsPerFrame, f.mSampleRate);
    AudioValueRange rates[4];
    getp(dev, A(kAudioDevicePropertyAvailableNominalSampleRates, GLOBAL), sizeof rates, &size, rates);
    check(size == 2 * sizeof rates[0] && rates[0].mMinimum == 44100 && rates[1].mMinimum == 48000, "sample rates 44100 and 48000 offered");
    printf("        latency in %u out %u frames, safety offset in %u out %u frames, zero time stamp period %u\n",
           (unsigned)get_u32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput), (unsigned)get_u32(dev, kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput),
           (unsigned)get_u32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeInput), (unsigned)get_u32(dev, kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput),
           (unsigned)get_u32(dev, kAudioDevicePropertyZeroTimeStampPeriod, GLOBAL));
    for (UInt32 e = 1; e <= CH; e += 2) {
        char a[64], b[64];
        get_str(dev, &(AudioObjectPropertyAddress){kAudioObjectPropertyElementName, kAudioObjectPropertyScopeInput, e}, a, sizeof a);
        get_str(dev, &(AudioObjectPropertyAddress){kAudioObjectPropertyElementName, kAudioObjectPropertyScopeOutput, e}, b, sizeof b);
        printf("        channel %u: input \"%s\", output \"%s\"\n", (unsigned)e, a, b);
    }
    status_line(st, sizeof st);
    printf("        %s\n", st);
    check(strstr(st, "running 1") != NULL, "the engine is streaming");
    printf("Letting the device clock settle (3 s)\n");
    sleep(3);

    double rate0 = get_f64(dev, kAudioDevicePropertyNominalSampleRate);
    io_run(&run, 1);
    if (!no_rate) {
        double other = rate0 == 48000 ? 44100 : 48000;
        printf("Sample rate change\n");
        set_rate(other);
        sleep(3);
        io_run(&run, 0);
        set_rate(rate0);
        sleep(2);
    }
    if (coremidi) coremidi_test(led);
    else if (led) {
        uint8_t on[3] = {0x9F, 50, 0x7F}, off[3] = {0x9F, 50, 0x00};
        int a = send_midi(on, 3);
        usleep(500000);
        int b = send_midi(off, 3);
        usleep(200000);
        check(a && b, "LED test: note on and off queued for the mixer (the first lit button should have flashed)");
    }
    status_line(st, sizeof st);
    printf("Final status\n        %s\n", st);
    printf("\n%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
