// Allen & Heath Xone:4D: CoreAudio AudioServerPlugIn (user space HAL driver).
// One device "Xone:4D" with an 8 channel input stream and an 8 channel output stream, 44.1 or 48 kHz, clocked by the
// mixer. The device object exists only while the mixer is plugged in and streaming.
// MIDI travels through three custom device properties (see x4d_shared.h); the xone4d-midi agent turns them into
// CoreMIDI ports, because a plug-in in the audio server cannot reach the user's MIDI server.
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "x4d_engine.h"
#include "x4d_shared.h"

enum { kPlugIn = kAudioObjectPlugInObject, kDevice = 2, kStreamIn = 3, kStreamOut = 4 };

static AudioServerPlugInHostRef gHost;
static _Atomic uint32_t gRefs = 1;
static _Atomic int gPresent;                 // the device object is published
static _Atomic uint32_t gRate = 48000;       // nominal rate (also while the mixer is unplugged)
static _Atomic int gIoClients;
static pthread_mutex_t gIoLock = PTHREAD_MUTEX_INITIALIZER, gMidiLock = PTHREAD_MUTEX_INITIALIZER;
static dispatch_queue_t gCtl;                // supervisor: plug, unplug, rate change requests
static dispatch_source_t gTimer, gMidiSrc;
static X4dConfig gCfg;
static int gBackoff, gWait;
static os_log_t gLog;

void x4d_activity(int on);                   // x4d_activity.m: keeps the service process out of background priority

static void plog(const char* line) {
    os_log(gLog, "%{public}s", line);
    if (getenv("X4D_LOG_STDERR")) fprintf(stderr, "%s\n", line);
}

// ---- configuration: Info.plist of the bundle, overridden by the environment (test harness) ------------------------

static int cfg_int(CFBundleRef b, CFStringRef key, const char* env) {
    const char* e = getenv(env);
    if (e) return atoi(e);
    CFTypeRef v = b ? CFBundleGetValueForInfoDictionaryKey(b, key) : NULL;
    int n = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberIntType, &n);
    return n;
}

static void load_config(void) {
    CFBundleRef b = CFBundleGetBundleWithIdentifier(CFSTR(X4D_BUNDLE_ID));
    char name[32] = "";
    const char* e = getenv("X4D_BACKEND");
    CFTypeRef v = b ? CFBundleGetValueForInfoDictionaryKey(b, CFSTR("X4DUsbBackend")) : NULL;
    if (e) snprintf(name, sizeof name, "%s", e);
    else if (v && CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString(v, name, sizeof name, kCFStringEncodingUTF8);
    gCfg.backend = !strcasecmp(name, "IOUSBLib") ? X4D_BACKEND_LIB : !strcasecmp(name, "IOUSBHost") ? X4D_BACKEND_HOST : X4D_BACKEND_AUTO;
    gCfg.tuning.out_transfers = cfg_int(b, CFSTR("X4DOutTransfers"), "X4D_OUT_TRANSFERS");
    gCfg.tuning.out_frames = cfg_int(b, CFSTR("X4DOutFrames"), "X4D_OUT_FRAMES");
    gCfg.tuning.in_transfers = cfg_int(b, CFSTR("X4DInTransfers"), "X4D_IN_TRANSFERS");
    gCfg.tuning.in_bytes = cfg_int(b, CFSTR("X4DInBytes"), "X4D_IN_BYTES");
}

// ---- supervisor ----------------------------------------------------------------------------------------------------

static void notify_device_list(void) {
    AudioObjectPropertyAddress a[2] = {{kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                                       {kAudioObjectPropertyOwnedObjects, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}};
    if (gHost) gHost->PropertiesChanged(gHost, kPlugIn, 2, a);
}

static void on_lost(void) {                  // any thread
    dispatch_async(gCtl, ^{
        if (!atomic_exchange(&gPresent, 0)) return;
        plog("xone4d: the mixer is gone; device removed");
        notify_device_list();
        x4d_stop();
        x4d_activity(0);
        // whoever was doing I/O on the device that is gone does not count for the next one
        pthread_mutex_lock(&gIoLock);
        atomic_store(&gIoClients, 0);
        x4d_io_end();
        pthread_mutex_unlock(&gIoLock);
        gBackoff = gWait = 0;
    });
}

static void supervise(void) {                // gCtl, every 2 s
    if (atomic_load(&gPresent)) {
        x4d_health();
        return;
    }
    if (gWait > 0) {
        gWait--;
        return;
    }
    if (!x4d_usb_present()) {
        gBackoff = 0;
        return;
    }
    int rc = x4d_start(atomic_load(&gRate), &gCfg, plog, on_lost);
    if (rc == X4D_OK) {
        gBackoff = 0;
        atomic_store(&gPresent, 1);
        x4d_activity(1);
        plog("xone4d: device published");
        notify_device_list();
        return;
    }
    char b[160];
    snprintf(b, sizeof b, "xone4d: start failed (%d%s); next try in %d s", rc, rc == X4D_BUSY ? ": another program has the mixer open" : "", 2 * (1 << gBackoff) + 2);
    plog(b);
    x4d_stop();
    gWait = 1 << gBackoff;                   // 2, 4, 8, 16, 32 s between tries: a mixer that does not answer is left alone
    if (gBackoff < 4) gBackoff++;
}

static void on_midi(void) { dispatch_source_merge_data(gMidiSrc, 1); }      // USB thread: no allocation, no lock

static void save_rate(uint32_t rate) {
    if (!gHost) return;
    double d = rate;
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberDoubleType, &d);
    gHost->WriteToStorage(gHost, CFSTR("sample rate"), n);
    CFRelease(n);
}

// ---- COM glue --------------------------------------------------------------------------------------------------------

static AudioServerPlugInDriverInterface gInterface;
static AudioServerPlugInDriverInterface* gInterfacePtr = &gInterface;
static AudioServerPlugInDriverRef gDriver = &gInterfacePtr;

static HRESULT X4D_QueryInterface(void* drv, REFIID iid, LPVOID* out) {
    if (drv != gDriver || !out) return kAudioHardwareBadObjectError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, iid);
    HRESULT rc = E_NOINTERFACE;
    if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
        atomic_fetch_add(&gRefs, 1);
        *out = gDriver;
        rc = 0;
    }
    CFRelease(req);
    return rc;
}
static ULONG X4D_AddRef(void* drv) { return drv == gDriver ? atomic_fetch_add(&gRefs, 1) + 1 : 0; }
static ULONG X4D_Release(void* drv) {
    if (drv != gDriver) return 0;
    uint32_t r = atomic_load(&gRefs);
    return r > 0 ? atomic_fetch_sub(&gRefs, 1) - 1 : 0;
}

static OSStatus X4D_Initialize(AudioServerPlugInDriverRef drv, AudioServerPlugInHostRef host) {
    if (drv != gDriver) return kAudioHardwareBadObjectError;
    gHost = host;
    gLog = os_log_create(X4D_BUNDLE_ID, "driver");
    load_config();
    CFPropertyListRef saved = NULL;
    if (host->CopyFromStorage(host, CFSTR("sample rate"), &saved) == 0 && saved) {
        double d = 0;
        if (CFGetTypeID(saved) == CFNumberGetTypeID()) CFNumberGetValue(saved, kCFNumberDoubleType, &d);
        if (d == 44100 || d == 48000) atomic_store(&gRate, (uint32_t)d);
        CFRelease(saved);
    }
    gCtl = dispatch_queue_create("xone4d.control", DISPATCH_QUEUE_SERIAL);
    gMidiSrc = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
    dispatch_source_set_event_handler(gMidiSrc, ^{
        AudioObjectPropertyAddress a = {kX4dPropertyMidiIn, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        if (gHost && atomic_load(&gPresent)) gHost->PropertiesChanged(gHost, kDevice, 1, &a);
    });
    dispatch_resume(gMidiSrc);
    x4d_midi_notify(on_midi);
    gTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gCtl);
    dispatch_source_set_timer(gTimer, dispatch_time(DISPATCH_TIME_NOW, 0), 2 * NSEC_PER_SEC, NSEC_PER_SEC / 4);
    dispatch_source_set_event_handler(gTimer, ^{ supervise(); });
    dispatch_resume(gTimer);
    plog("xone4d: plug-in initialized (version " X4D_VERSION ")");
    return 0;
}

static OSStatus X4D_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo* c, AudioObjectID* out) {
    (void)d, (void)desc, (void)c, (void)out;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus X4D_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID dev) {
    (void)d, (void)dev;
    return kAudioHardwareUnsupportedOperationError;
}
static OSStatus X4D_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo* c) {
    (void)c;
    return d == gDriver && dev == kDevice ? 0 : kAudioHardwareBadObjectError;
}
static OSStatus X4D_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID dev, const AudioServerPlugInClientInfo* c) {
    (void)c;
    return d == gDriver && dev == kDevice ? 0 : kAudioHardwareBadObjectError;
}

// The host calls this after RequestDeviceConfigurationChange, with I/O stopped. action: the new sample rate.
static OSStatus X4D_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 action, void* info) {
    (void)info;
    if (d != gDriver || dev != kDevice) return kAudioHardwareBadObjectError;
    if (action != 44100 && action != 48000) return kAudioHardwareIllegalOperationError;
    if (x4d_running()) {
        if (x4d_set_rate((uint32_t)action) != X4D_OK) {
            plog("xone4d: the mixer did not take the new sample rate");
            return kAudioHardwareUnspecifiedError;
        }
    }
    atomic_store(&gRate, (uint32_t)action);
    save_rate((uint32_t)action);
    return 0;
}
static OSStatus X4D_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt64 action, void* info) {
    (void)d, (void)dev, (void)action, (void)info;
    return 0;
}

// ---- properties ------------------------------------------------------------------------------------------------------

static AudioStreamBasicDescription format_at(double rate) {
    AudioStreamBasicDescription f = {rate, kAudioFormatLinearPCM, kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
                                     4 * X4D_CH, 1, 4 * X4D_CH, X4D_CH, 32, 0};
    return f;
}

static CFStringRef channel_name(int input, UInt32 element) {      // element 1..8
    static const char* const in[4] = {"CH1 / Mic", "CH2 / FX2", "CH3 / FX1", "CH4 / Mix"};
    if (element < 1 || element > X4D_CH) return CFSTR("");
    UInt32 pair = (element - 1) / 2;
    if (input) return CFStringCreateWithFormat(NULL, NULL, CFSTR("USB %u (%s %s)"), (unsigned)element, in[pair], element & 1 ? "L" : "R");
    return CFStringCreateWithFormat(NULL, NULL, CFSTR("USB %u (CH%u %s)"), (unsigned)element, (unsigned)pair + 1, element & 1 ? "L" : "R");
}

#define SCALAR(type, value)                                                    \
    do {                                                                       \
        *size = sizeof(type);                                                  \
        if (out) {                                                             \
            if (max < sizeof(type)) return kAudioHardwareBadPropertySizeError; \
            *(type*)out = (value);                                             \
        }                                                                      \
        return 0;                                                              \
    } while (0)

// items: how many exist; writes as many as fit
#define ARRAY(type, items, src)                                               \
    do {                                                                      \
        UInt32 n_ = (UInt32)(items);                                          \
        if (out) {                                                            \
            if (max / sizeof(type) < n_) n_ = max / (UInt32)sizeof(type);     \
            memcpy(out, (src), n_ * sizeof(type));                            \
        }                                                                     \
        *size = n_ * (UInt32)sizeof(type);                                    \
        return 0;                                                             \
    } while (0)

// out == NULL: only the size is wanted
static OSStatus get(AudioObjectID obj, const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q, UInt32 max, UInt32* size, void* out) {
    UInt32 rate = atomic_load(&gRate);
    int present = atomic_load(&gPresent);
    if (obj == kPlugIn) switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass: SCALAR(AudioClassID, kAudioObjectClassID);
            case kAudioObjectPropertyClass: SCALAR(AudioClassID, kAudioPlugInClassID);
            case kAudioObjectPropertyOwner: SCALAR(AudioObjectID, kAudioObjectUnknown);
            case kAudioObjectPropertyManufacturer: SCALAR(CFStringRef, CFSTR(X4D_MANUFACTURER));
            case kAudioObjectPropertyOwnedObjects:
            case kAudioPlugInPropertyDeviceList: {
                AudioObjectID ids[1] = {kDevice};
                ARRAY(AudioObjectID, present ? 1 : 0, ids);
            }
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                AudioObjectID id = kAudioObjectUnknown;
                if (q && qsize == sizeof(CFStringRef) && *(CFStringRef*)q && present && CFStringCompare(*(CFStringRef*)q, CFSTR(X4D_DEVICE_UID), 0) == kCFCompareEqualTo) id = kDevice;
                SCALAR(AudioObjectID, id);
            }
            case kAudioPlugInPropertyBoxList:
            case kAudioPlugInPropertyClockDeviceList: ARRAY(AudioObjectID, 0, NULL);
            case kAudioPlugInPropertyTranslateUIDToBox:
            case kAudioPlugInPropertyTranslateUIDToClockDevice: SCALAR(AudioObjectID, kAudioObjectUnknown);
            case kAudioPlugInPropertyResourceBundle: SCALAR(CFStringRef, CFSTR(""));
            default: return kAudioHardwareUnknownPropertyError;
        }
    if (obj == kDevice) {
        int in_scope = a->mScope == kAudioObjectPropertyScopeInput, out_scope = a->mScope == kAudioObjectPropertyScopeOutput;
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass: SCALAR(AudioClassID, kAudioObjectClassID);
            case kAudioObjectPropertyClass: SCALAR(AudioClassID, kAudioDeviceClassID);
            case kAudioObjectPropertyOwner: SCALAR(AudioObjectID, kPlugIn);
            case kAudioObjectPropertyName: SCALAR(CFStringRef, CFSTR(X4D_DEVICE_NAME));
            case kAudioObjectPropertyManufacturer: SCALAR(CFStringRef, CFSTR(X4D_MANUFACTURER));
            case kAudioObjectPropertyModelName: SCALAR(CFStringRef, CFSTR("Xone:4D"));
            case kAudioObjectPropertyFirmwareVersion: {
                X4dStats s;
                x4d_stats_peek(&s);
                SCALAR(CFStringRef, CFStringCreateWithFormat(NULL, NULL, CFSTR("1.%d.%d"), s.firmware[2] / 10, s.firmware[2] % 10));
            }
            case kAudioObjectPropertyElementName:
                if ((!in_scope && !out_scope) || a->mElement < 1 || a->mElement > X4D_CH) return kAudioHardwareUnknownPropertyError;
                SCALAR(CFStringRef, channel_name(in_scope, a->mElement));
            case kAudioObjectPropertyOwnedObjects:
            case kAudioDevicePropertyStreams: {
                AudioObjectID ids[2] = {kStreamIn, kStreamOut};
                if (in_scope) ARRAY(AudioObjectID, 1, &ids[0]);
                if (out_scope) ARRAY(AudioObjectID, 1, &ids[1]);
                ARRAY(AudioObjectID, 2, ids);
            }
            case kAudioDevicePropertyDeviceUID: SCALAR(CFStringRef, CFSTR(X4D_DEVICE_UID));
            case kAudioDevicePropertyModelUID: SCALAR(CFStringRef, CFSTR(X4D_MODEL_UID));
            case kAudioDevicePropertyTransportType: SCALAR(UInt32, kAudioDeviceTransportTypeUSB);
            case kAudioDevicePropertyRelatedDevices: {
                AudioObjectID ids[1] = {kDevice};
                ARRAY(AudioObjectID, 1, ids);
            }
            case kAudioDevicePropertyClockDomain: SCALAR(UInt32, 0);
            case kAudioDevicePropertyDeviceIsAlive: SCALAR(UInt32, present ? 1 : 0);
            case kAudioDevicePropertyDeviceIsRunning: SCALAR(UInt32, atomic_load(&gIoClients) > 0);
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: SCALAR(UInt32, 1);
            case kAudioDevicePropertyLatency: SCALAR(UInt32, (UInt32)(in_scope ? x4d_in_latency() : x4d_out_latency()));
            case kAudioDevicePropertySafetyOffset: SCALAR(UInt32, (UInt32)(in_scope ? x4d_in_safety() : x4d_out_safety()));
            case kAudioObjectPropertyControlList: ARRAY(AudioObjectID, 0, NULL);
            case kAudioDevicePropertyNominalSampleRate: SCALAR(Float64, (Float64)rate);
            case kAudioDevicePropertyAvailableNominalSampleRates: {
                AudioValueRange r[2] = {{44100, 44100}, {48000, 48000}};
                ARRAY(AudioValueRange, 2, r);
            }
            case kAudioDevicePropertyIsHidden: SCALAR(UInt32, 0);
            case kAudioDevicePropertyZeroTimeStampPeriod: SCALAR(UInt32, X4D_ZTS_PERIOD);
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                UInt32 ch[2] = {1, 2};
                *size = sizeof ch;
                if (out) {
                    if (max < sizeof ch) return kAudioHardwareBadPropertySizeError;
                    memcpy(out, ch, sizeof ch);
                }
                return 0;
            }
            case kAudioDevicePropertyPreferredChannelLayout: {
                UInt32 need = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + X4D_CH * sizeof(AudioChannelDescription));
                *size = need;
                if (out) {
                    if (max < need) return kAudioHardwareBadPropertySizeError;
                    AudioChannelLayout* l = out;
                    memset(l, 0, need);
                    l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
                    l->mNumberChannelDescriptions = X4D_CH;
                    for (UInt32 i = 0; i < X4D_CH; i++) {
                        l->mChannelDescriptions[i].mChannelLabel = i == 0 ? kAudioChannelLabel_Left : i == 1 ? kAudioChannelLabel_Right : kAudioChannelLabel_Discrete_0 + i;
                    }
                }
                return 0;
            }
            case kAudioObjectPropertyCustomPropertyInfoList: {
                AudioServerPlugInCustomPropertyInfo info[3] = {
                    {kX4dPropertyMidiIn, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone},
                    {kX4dPropertyMidiOut, kAudioServerPlugInCustomPropertyDataTypeCFPropertyList, kAudioServerPlugInCustomPropertyDataTypeNone},
                    {kX4dPropertyStatus, kAudioServerPlugInCustomPropertyDataTypeCFString, kAudioServerPlugInCustomPropertyDataTypeNone}};
                ARRAY(AudioServerPlugInCustomPropertyInfo, 3, info);
            }
            case kX4dPropertyMidiIn: {       // CFData: X4dMidiWire records, oldest first; reading empties the queue
                *size = sizeof(CFPropertyListRef);
                if (out) {
                    if (max < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                    X4dMidiEvent ev[256];
                    X4dMidiWire w[256];
                    pthread_mutex_lock(&gMidiLock);          // the queue has one reader
                    int n = x4d_midi_recv(ev, 256);
                    pthread_mutex_unlock(&gMidiLock);
                    for (int i = 0; i < n; i++) w[i] = (X4dMidiWire){ev[i].host_time, ev[i].len, {ev[i].b[0], ev[i].b[1], ev[i].b[2]}, 0};
                    *(CFPropertyListRef*)out = CFDataCreate(NULL, (const UInt8*)w, n * (CFIndex)sizeof w[0]);
                }
                return 0;
            }
            case kX4dPropertyMidiOut: {      // write only; reads give empty data
                *size = sizeof(CFPropertyListRef);
                if (out) {
                    if (max < sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
                    *(CFPropertyListRef*)out = CFDataCreate(NULL, NULL, 0);
                }
                return 0;
            }
            case kX4dPropertyStatus: {
                X4dStats s;
                x4d_stats_peek(&s);
                SCALAR(CFStringRef,
                       CFStringCreateWithFormat(NULL, NULL,
                                                CFSTR("version " X4D_VERSION "; running %d; rate %u (measured %.2f); firmware 1.%d.%d; status 0x%02x; real-time %d; "
                                                      "frames in %llu out %llu; transfer errors in %u out %u; mixer underruns %u; late frames %u; resyncs %u; "
                                                      "input gaps %u; clock resets %u; stream restarts %u; midi in %u (dropped %u) out %u bytes; io clients %d"),
                                                s.running && !s.lost, (unsigned)s.rate, s.measured_rate, s.firmware[2] / 10, s.firmware[2] % 10, s.status, s.realtime,
                                                (unsigned long long)s.in_frames, (unsigned long long)s.out_frames, (unsigned)s.in_bad, (unsigned)s.out_bad,
                                                (unsigned)s.dev_underruns, (unsigned)s.out_late, (unsigned)s.out_resync, (unsigned)s.in_gap, (unsigned)s.clock_resets,
                                                (unsigned)s.recoveries, (unsigned)s.midi_in_msgs, (unsigned)s.midi_in_dropped, (unsigned)s.midi_out_bytes,
                                                atomic_load(&gIoClients)));
            }
            default: return kAudioHardwareUnknownPropertyError;
        }
    }
    if (obj == kStreamIn || obj == kStreamOut) {
        int input = obj == kStreamIn;
        switch (a->mSelector) {
            case kAudioObjectPropertyBaseClass: SCALAR(AudioClassID, kAudioObjectClassID);
            case kAudioObjectPropertyClass: SCALAR(AudioClassID, kAudioStreamClassID);
            case kAudioObjectPropertyOwner: SCALAR(AudioObjectID, kDevice);
            case kAudioObjectPropertyName: SCALAR(CFStringRef, input ? CFSTR("Xone:4D USB inputs") : CFSTR("Xone:4D USB outputs"));
            case kAudioObjectPropertyOwnedObjects: ARRAY(AudioObjectID, 0, NULL);
            case kAudioStreamPropertyIsActive: SCALAR(UInt32, 1);
            case kAudioStreamPropertyDirection: SCALAR(UInt32, input ? 1 : 0);
            case kAudioStreamPropertyTerminalType: SCALAR(UInt32, kAudioStreamTerminalTypeLine);
            case kAudioStreamPropertyStartingChannel: SCALAR(UInt32, 1);
            case kAudioStreamPropertyLatency: SCALAR(UInt32, 0);
            case kAudioStreamPropertyVirtualFormat:
            case kAudioStreamPropertyPhysicalFormat: SCALAR(AudioStreamBasicDescription, format_at(rate));
            case kAudioStreamPropertyAvailableVirtualFormats:
            case kAudioStreamPropertyAvailablePhysicalFormats: {
                AudioStreamRangedDescription r[2] = {{format_at(44100), {44100, 44100}}, {format_at(48000), {48000, 48000}}};
                ARRAY(AudioStreamRangedDescription, 2, r);
            }
            default: return kAudioHardwareUnknownPropertyError;
        }
    }
    return kAudioHardwareBadObjectError;
}

static Boolean X4D_HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress* a) {
    (void)pid;
    UInt32 size = 0;
    return d == gDriver && a && get(obj, a, 0, NULL, 0, &size, NULL) == 0;
}

static int settable(AudioObjectID obj, AudioObjectPropertySelector s) {
    if (obj == kDevice) return s == kAudioDevicePropertyNominalSampleRate || s == kX4dPropertyMidiOut;
    if (obj == kStreamIn || obj == kStreamOut) return s == kAudioStreamPropertyVirtualFormat || s == kAudioStreamPropertyPhysicalFormat || s == kAudioStreamPropertyIsActive;
    return 0;
}

static OSStatus X4D_IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress* a, Boolean* out) {
    (void)pid;
    UInt32 size = 0;
    if (d != gDriver || !a || !out) return kAudioHardwareIllegalOperationError;
    OSStatus rc = get(obj, a, 0, NULL, 0, &size, NULL);
    if (rc) return rc;
    *out = (Boolean)settable(obj, a->mSelector);
    return 0;
}

static OSStatus X4D_GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q, UInt32* out) {
    (void)pid;
    if (d != gDriver || !a || !out) return kAudioHardwareIllegalOperationError;
    return get(obj, a, qsize, q, 0, out, NULL);
}

static OSStatus X4D_GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q, UInt32 max, UInt32* size, void* out) {
    (void)pid;
    if (d != gDriver || !a || !size || !out) return kAudioHardwareIllegalOperationError;
    return get(obj, a, qsize, q, max, size, out);
}

static void request_rate(uint32_t rate) {
    // the host calls PerformDeviceConfigurationChange later, with I/O stopped; it must not be asked from this thread
    dispatch_async(gCtl, ^{
        if (gHost) gHost->RequestDeviceConfigurationChange(gHost, kDevice, rate, NULL);
    });
}

static OSStatus X4D_SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress* a, UInt32 qsize, const void* q, UInt32 size, const void* data) {
    (void)pid, (void)qsize, (void)q;
    if (d != gDriver || !a || !data) return kAudioHardwareIllegalOperationError;
    UInt32 s = 0;
    OSStatus rc = get(obj, a, 0, NULL, 0, &s, NULL);
    if (rc) return rc;
    if (!settable(obj, a->mSelector)) return kAudioHardwareUnsupportedOperationError;
    switch (a->mSelector) {
        case kAudioDevicePropertyNominalSampleRate: {
            if (size != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
            Float64 r = *(const Float64*)data;
            if (r != 44100 && r != 48000) return kAudioHardwareIllegalOperationError;
            if ((uint32_t)r != atomic_load(&gRate)) request_rate((uint32_t)r);
            return 0;
        }
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: {
            if (size != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            const AudioStreamBasicDescription* f = data;
            AudioStreamBasicDescription want = format_at(f->mSampleRate);
            if ((f->mSampleRate != 44100 && f->mSampleRate != 48000) || f->mFormatID != want.mFormatID || f->mChannelsPerFrame != want.mChannelsPerFrame ||
                f->mBitsPerChannel != want.mBitsPerChannel || f->mBytesPerFrame != want.mBytesPerFrame || !(f->mFormatFlags & kAudioFormatFlagIsFloat))
                return kAudioDeviceUnsupportedFormatError;
            if ((uint32_t)f->mSampleRate != atomic_load(&gRate)) request_rate((uint32_t)f->mSampleRate);
            return 0;
        }
        case kAudioStreamPropertyIsActive: return 0;      // both streams are always on
        case kX4dPropertyMidiOut: {
            if (size != sizeof(CFPropertyListRef)) return kAudioHardwareBadPropertySizeError;
            CFPropertyListRef p = *(const CFPropertyListRef*)data;
            if (!p || CFGetTypeID(p) != CFDataGetTypeID()) return kAudioHardwareIllegalOperationError;
            const UInt8* b = CFDataGetBytePtr(p);
            CFIndex n = CFDataGetLength(p);
            // all or nothing in pieces of at most 128 bytes, so that a long message is not cut by a full queue
            OSStatus r = 0;
            pthread_mutex_lock(&gMidiLock);              // and one writer
            for (CFIndex off = 0; off < n && !r; off += 128)
                if (!x4d_midi_send(b + off, (int)(n - off < 128 ? n - off : 128))) r = kAudioHardwareNotRunningError;
            pthread_mutex_unlock(&gMidiLock);
            return r;
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

// ---- I/O -------------------------------------------------------------------------------------------------------------

static OSStatus X4D_StartIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client) {
    (void)client;
    if (d != gDriver || dev != kDevice) return kAudioHardwareBadObjectError;
    if (!atomic_load(&gPresent) || !x4d_running()) return kAudioHardwareNotRunningError;
    pthread_mutex_lock(&gIoLock);
    if (atomic_fetch_add(&gIoClients, 1) == 0) x4d_io_begin();
    pthread_mutex_unlock(&gIoLock);
    return 0;
}

static OSStatus X4D_StopIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client) {
    (void)client;
    if (d != gDriver || dev != kDevice) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&gIoLock);
    if (atomic_load(&gIoClients) > 0 && atomic_fetch_sub(&gIoClients, 1) == 1) x4d_io_end();
    pthread_mutex_unlock(&gIoLock);
    return 0;
}

static OSStatus X4D_GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, Float64* sample, UInt64* host, UInt64* seed) {
    (void)client;
    if (d != gDriver || dev != kDevice) return kAudioHardwareBadObjectError;
    x4d_zero_timestamp(sample, host);
    *seed = 1;
    return 0;
}

static OSStatus X4D_WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, Boolean* will, Boolean* in_place) {
    (void)client;
    if (d != gDriver || dev != kDevice) return kAudioHardwareBadObjectError;
    *will = op == kAudioServerPlugInIOOperationReadInput || op == kAudioServerPlugInIOOperationWriteMix;
    *in_place = true;
    return 0;
}

static OSStatus X4D_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo* info) {
    (void)d, (void)dev, (void)client, (void)op, (void)frames, (void)info;
    return 0;
}

static OSStatus X4D_DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 client, UInt32 op, UInt32 frames,
                                  const AudioServerPlugInIOCycleInfo* info, void* main_buffer, void* secondary) {
    (void)client, (void)secondary;
    if (d != gDriver || dev != kDevice) return kAudioHardwareBadObjectError;
    if (op == kAudioServerPlugInIOOperationReadInput && stream == kStreamIn) x4d_read((int64_t)info->mInputTime.mSampleTime, main_buffer, frames);
    else if (op == kAudioServerPlugInIOOperationWriteMix && stream == kStreamOut) x4d_write((int64_t)info->mOutputTime.mSampleTime, main_buffer, frames);
    return 0;
}

static OSStatus X4D_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo* info) {
    (void)d, (void)dev, (void)client, (void)op, (void)frames, (void)info;
    return 0;
}

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    X4D_QueryInterface,
    X4D_AddRef,
    X4D_Release,
    X4D_Initialize,
    X4D_CreateDevice,
    X4D_DestroyDevice,
    X4D_AddDeviceClient,
    X4D_RemoveDeviceClient,
    X4D_PerformDeviceConfigurationChange,
    X4D_AbortDeviceConfigurationChange,
    X4D_HasProperty,
    X4D_IsPropertySettable,
    X4D_GetPropertyDataSize,
    X4D_GetPropertyData,
    X4D_SetPropertyData,
    X4D_StartIO,
    X4D_StopIO,
    X4D_GetZeroTimeStamp,
    X4D_WillDoIOOperation,
    X4D_BeginIOOperation,
    X4D_DoIOOperation,
    X4D_EndIOOperation,
};

// the factory named in Info.plist (CFPlugInFactories)
__attribute__((visibility("default"))) void* X4D_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    return CFEqual(type, kAudioServerPlugInTypeUUID) ? gDriver : NULL;
}
