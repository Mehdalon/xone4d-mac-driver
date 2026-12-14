// Back end "IOUSBLib": IOKit's classic USB interface user client (IOUSBInterfaceInterface). See x4d_usb.h.
// The asynchronous completions are run-loop sources; the run loop belongs to a thread of our own with real-time
// (time constraint) scheduling, so a completion is handled within a fraction of a millisecond even on a busy machine.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/usb/IOUSBLib.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

#include "x4d_usb.h"

typedef IOUSBInterfaceInterface700 Ifc;
#define MAX_PIPES 8

typedef struct {
    Ifc** ifc[2];
    CFRunLoopSourceRef src[2];
    IONotificationPortRef port;
    io_object_t note;
    pthread_t thread;
    CFRunLoopRef rl;
    dispatch_semaphore_t ready;
    struct { uint8_t addr, iface, ref; } pipe[MAX_PIPES];
    int npipes, realtime, gone_sent;
    X4dLog log;
    void (*gone)(void*);
    void* gone_ctx;
} Lib;

typedef struct { Lib* u; X4dXfer* owner; uint8_t* buf; uint32_t len; uint8_t iface, ref, in; } LibXfer;

static void say(Lib* u, const char* what, int i, IOReturn rc) {
    char b[160];
    snprintf(b, sizeof b, "usb (IOUSBLib): %s %d failed: 0x%08x", what, i, (unsigned)rc);
    if (u->log) u->log(b);
}

static void on_interest(void* refcon, io_service_t service, uint32_t type, void* arg) {
    (void)service;
    (void)arg;
    Lib* u = refcon;
    if (type == kIOMessageServiceIsTerminated && !u->gone_sent && u->gone) {
        u->gone_sent = 1;
        u->gone(u->gone_ctx);
    }
}

static void* run(void* a) {
    Lib* u = a;
    pthread_setname_np("xone4d usb");
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ms = 1e6 * tb.denom / tb.numer;
    // every millisecond up to 0.2 ms of work, done within 0.6 ms
    thread_time_constraint_policy_data_t p = {(uint32_t)(1.0 * ms), (uint32_t)(0.2 * ms), (uint32_t)(0.6 * ms), 1};
    thread_port_t me = mach_thread_self();
    u->realtime = thread_policy_set(me, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&p, THREAD_TIME_CONSTRAINT_POLICY_COUNT) == KERN_SUCCESS;
    mach_port_deallocate(mach_task_self(), me);
    u->rl = CFRunLoopGetCurrent();
    for (int i = 0; i < 2; i++)
        if (u->src[i]) CFRunLoopAddSource(u->rl, u->src[i], kCFRunLoopDefaultMode);
    if (u->port) CFRunLoopAddSource(u->rl, IONotificationPortGetRunLoopSource(u->port), kCFRunLoopDefaultMode);
    dispatch_semaphore_signal(u->ready);
    CFRunLoopRun();
    return NULL;
}

static void release_all(Lib* u) {
    if (u->note) IOObjectRelease(u->note);
    if (u->port) IONotificationPortDestroy(u->port);
    for (int i = 1; i >= 0; i--) {
        if (u->src[i]) CFRelease(u->src[i]);
        if (u->ifc[i]) {
            (*u->ifc[i])->USBInterfaceClose(u->ifc[i]);
            (*u->ifc[i])->Release(u->ifc[i]);
        }
    }
    free(u);
}

static int l_open(void** impl, X4dLog log, void (*gone)(void*), void* ctx) {
    Lib* u = calloc(1, sizeof *u);
    u->log = log;
    u->gone = gone;
    u->gone_ctx = ctx;
    for (int i = 0; i < 2; i++) {
        io_service_t s = x4d_usb_find_interface(i);
        if (!s) {
            release_all(u);
            return X4D_USB_NOT_FOUND;
        }
        IOCFPlugInInterface** plug = NULL;
        SInt32 score = 0;
        IOReturn rc = IOCreatePlugInInterfaceForService(s, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
        if (rc == kIOReturnSuccess && plug) {
            HRESULT hr = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID700), (LPVOID*)&u->ifc[i]);
            IODestroyPlugInInterface(plug);
            if (hr || !u->ifc[i]) rc = kIOReturnUnsupported;
        }
        if (rc == kIOReturnSuccess) {
            rc = (*u->ifc[i])->USBInterfaceOpen(u->ifc[i]);
            if (rc != kIOReturnSuccess) {
                (*u->ifc[i])->Release(u->ifc[i]);
                u->ifc[i] = NULL;
            }
        }
        if (rc == kIOReturnSuccess) rc = (*u->ifc[i])->CreateInterfaceAsyncEventSource(u->ifc[i], &u->src[i]);
        if (rc == kIOReturnSuccess && i == 0) {
            u->port = IONotificationPortCreate(0);
            if (u->port) IOServiceAddInterestNotification(u->port, s, kIOGeneralInterest, on_interest, u, &u->note);
        }
        IOObjectRelease(s);
        if (rc != kIOReturnSuccess) {
            say(u, "open interface", i, rc);
            release_all(u);
            return rc == kIOReturnExclusiveAccess ? X4D_USB_BUSY : X4D_USB_FAILED;
        }
    }
    u->ready = dispatch_semaphore_create(0);
    if (pthread_create(&u->thread, NULL, run, u)) {
        release_all(u);
        return X4D_USB_FAILED;
    }
    dispatch_semaphore_wait(u->ready, DISPATCH_TIME_FOREVER);
    *impl = u;
    return X4D_USB_OK;
}

static void l_sync(void* impl, void (*fn)(void*), void* ctx) {
    Lib* u = impl;
    if (pthread_equal(pthread_self(), u->thread)) {
        fn(ctx);
        return;
    }
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    CFRunLoopPerformBlock(u->rl, kCFRunLoopDefaultMode, ^{
        fn(ctx);
        dispatch_semaphore_signal(done);
    });
    CFRunLoopWakeUp(u->rl);
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    dispatch_release(done);
}

static void nothing(void* c) { (void)c; }

static void l_abort(void* impl) {
    Lib* u = impl;
    for (int i = 0; i < u->npipes; i++) (*u->ifc[u->pipe[i].iface])->AbortPipe(u->ifc[u->pipe[i].iface], u->pipe[i].ref);
    l_sync(u, nothing, NULL);
}

static void stop_loop(void* c) { CFRunLoopStop(((Lib*)c)->rl); }

static void l_close(void* impl) {
    Lib* u = impl;
    l_abort(u);
    u->gone = NULL;
    CFRunLoopPerformBlock(u->rl, kCFRunLoopDefaultMode, ^{ stop_loop(u); });
    CFRunLoopWakeUp(u->rl);
    pthread_join(u->thread, NULL);
    dispatch_release(u->ready);
    release_all(u);
}

static int l_realtime(void* impl) { return ((Lib*)impl)->realtime; }

static int l_select(void* impl, XoneEps* eps) {
    Lib* u = impl;
    *eps = (XoneEps){{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, 2};
    u->npipes = 0;
    for (int i = 0; i < 2; i++) {
        IOReturn rc = (*u->ifc[i])->SetAlternateInterface(u->ifc[i], 1);
        if (rc != kIOReturnSuccess) {
            say(u, "alternate setting 1 on interface", i, rc);
            return -1;
        }
    }
    for (int i = 0; i < 2; i++) {
        UInt8 n = 0;
        (*u->ifc[i])->GetNumEndpoints(u->ifc[i], &n);
        for (UInt8 ref = 1; ref <= n && u->npipes < MAX_PIPES; ref++) {
            UInt8 dir = 0, num = 0, type = 0, interval = 0;
            UInt16 mps = 0;
            if ((*u->ifc[i])->GetPipeProperties(u->ifc[i], ref, &dir, &num, &type, &mps, &interval) != kIOReturnSuccess) continue;
            XoneEp ep = {(uint8_t)(num | (dir == kUSBIn ? 0x80 : 0)), type, mps};
            u->pipe[u->npipes].addr = ep.addr;
            u->pipe[u->npipes].iface = (uint8_t)i;
            u->pipe[u->npipes++].ref = ref;
            if (type != kUSBBulk && type != kUSBInterrupt) continue;
            if (i == 0 && dir == kUSBOut) eps->pcm_out = ep;
            if (i == 0 && dir == kUSBIn) eps->midi_in = ep;
            if (i == 1 && dir == kUSBIn) eps->pcm_in = ep;
        }
    }
    return eps->pcm_out.addr && eps->pcm_in.addr && eps->midi_in.addr ? 0 : -1;
}

static int l_control(void* impl, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len, int timeout_ms) {
    Lib* u = impl;
    IOUSBDevRequestTO r = {type, req, val, idx, len, data, 0, (UInt32)timeout_ms, (UInt32)timeout_ms};
    IOReturn rc = (*u->ifc[0])->ControlRequestTO(u->ifc[0], 0, &r);
    if (rc != kIOReturnSuccess) {
        say(u, "control request", req, rc);
        return -1;
    }
    return (int)r.wLenDone;
}

static int find_pipe(Lib* u, uint8_t addr) {
    for (int i = 0; i < u->npipes; i++)
        if (u->pipe[i].addr == addr) return i;
    return -1;
}

// sends CLEAR_FEATURE(ENDPOINT_HALT) to the endpoint and resets the host's data toggle
static int l_clear_halt(void* impl, uint8_t addr) {
    Lib* u = impl;
    int k = find_pipe(u, addr);
    if (k < 0) return -1;
    IOReturn rc = (*u->ifc[u->pipe[k].iface])->ClearPipeStallBothEnds(u->ifc[u->pipe[k].iface], u->pipe[k].ref);
    if (rc != kIOReturnSuccess) say(u, "clear halt on endpoint", addr, rc);
    return rc == kIOReturnSuccess ? 0 : -1;
}

static void* l_xfer_new(void* impl, X4dXfer* owner, uint8_t addr, uint32_t length) {
    Lib* u = impl;
    int k = find_pipe(u, addr);
    if (k < 0) return NULL;
    LibXfer* x = calloc(1, sizeof *x);
    x->u = u;
    x->owner = owner;
    x->len = length;
    x->iface = u->pipe[k].iface;
    x->ref = u->pipe[k].ref;
    x->in = addr >> 7;
    if (posix_memalign((void**)&x->buf, 4096, (length + 4095) & ~4095u)) {
        free(x);
        return NULL;
    }
    return x;
}
static uint8_t* l_xfer_buf(void* xi) { return ((LibXfer*)xi)->buf; }

static void on_done(void* refcon, IOReturn result, void* arg0) {
    uint64_t t = mach_absolute_time();
    x4d_xfer_complete(((LibXfer*)refcon)->owner, (int)result, (uint32_t)(uintptr_t)arg0, t);
}

static int l_xfer_submit(void* xi) {
    LibXfer* x = xi;
    Ifc** f = x->u->ifc[x->iface];
    IOReturn rc = x->in ? (*f)->ReadPipeAsync(f, x->ref, x->buf, x->len, on_done, x) : (*f)->WritePipeAsync(f, x->ref, x->buf, x->len, on_done, x);
    return rc == kIOReturnSuccess ? 0 : (int)rc;
}
static void l_xfer_free(void* xi) {
    free(((LibXfer*)xi)->buf);
    free(xi);
}

const X4dUsbOps x4d_usb_lib_ops = {"IOUSBLib", l_open, l_close, l_realtime, l_select, l_control, l_clear_halt, l_abort,
                                   l_xfer_new, l_xfer_buf, l_xfer_submit, l_xfer_free, l_sync};
