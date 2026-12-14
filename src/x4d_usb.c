// See x4d_usb.h: choice of the back end and what both share.
#include "x4d_usb.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <stdlib.h>

struct X4dUsb { const X4dUsbOps* ops; void* impl; };
struct X4dXfer { X4dUsb* u; void* xi; X4dXferDone done; void* ctx; };

// The interface nub: found below the device (matching on vendor and product), by its bInterfaceNumber.
unsigned int x4d_usb_find_interface(int n) {
    CFMutableDictionaryRef m = IOServiceMatching("IOUSBHostDevice");
    if (!m) return 0;
    int vid = XONE_VID, pid = XONE_PID;
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberIntType, &vid), p = CFNumberCreate(NULL, kCFNumberIntType, &pid);
    CFDictionarySetValue(m, CFSTR("idVendor"), v);
    CFDictionarySetValue(m, CFSTR("idProduct"), p);
    CFRelease(v);
    CFRelease(p);
    io_service_t dev = IOServiceGetMatchingService(0, m), found = 0;      // consumes m; 0 = the default main port
    if (!dev) return 0;
    io_iterator_t it = 0;
    if (IORegistryEntryGetChildIterator(dev, kIOServicePlane, &it) == KERN_SUCCESS) {
        for (io_service_t c; !found && (c = IOIteratorNext(it));) {
            CFTypeRef num = IOObjectConformsTo(c, "IOUSBHostInterface") ? IORegistryEntryCreateCFProperty(c, CFSTR("bInterfaceNumber"), NULL, 0) : NULL;
            int k = -1;
            if (num && CFGetTypeID(num) == CFNumberGetTypeID()) CFNumberGetValue(num, kCFNumberIntType, &k);
            if (num) CFRelease(num);
            if (k == n) found = c;
            else IOObjectRelease(c);
        }
        IOObjectRelease(it);
    }
    IOObjectRelease(dev);
    return found;
}

int x4d_usb_present(void) {
    io_service_t a = x4d_usb_find_interface(0), b = x4d_usb_find_interface(1);
    if (a) IOObjectRelease(a);
    if (b) IOObjectRelease(b);
    return a && b;
}

int x4d_usb_open(X4dUsb** out, int backend, X4dLog log, void (*gone)(void*), void* ctx) {
    *out = NULL;
    if (!x4d_usb_present()) return X4D_USB_NOT_FOUND;
    const X4dUsbOps* order[2] = {&x4d_usb_lib_ops, &x4d_usb_host_ops};
    int n = 2, rc = X4D_USB_FAILED;
    if (backend == X4D_BACKEND_LIB) n = 1;
    if (backend == X4D_BACKEND_HOST) order[0] = &x4d_usb_host_ops, n = 1;
    for (int i = 0; i < n; i++) {
        void* impl = NULL;
        rc = order[i]->open(&impl, log, gone, ctx);
        if (rc == X4D_USB_OK) {
            X4dUsb* u = calloc(1, sizeof *u);
            u->ops = order[i];
            u->impl = impl;
            *out = u;
            return X4D_USB_OK;
        }
        if (rc == X4D_USB_BUSY || rc == X4D_USB_NOT_FOUND) break;       // the other back end would get the same answer
    }
    return rc;
}

void x4d_usb_close(X4dUsb* u) {
    if (!u) return;
    u->ops->close(u->impl);
    free(u);
}
const char* x4d_usb_backend(X4dUsb* u) { return u->ops->name; }
int x4d_usb_realtime(X4dUsb* u) { return u->ops->realtime(u->impl); }
int x4d_usb_select(X4dUsb* u, XoneEps* eps) { return u->ops->select(u->impl, eps); }
int x4d_usb_control(X4dUsb* u, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len, int timeout_ms) {
    return u->ops->control(u->impl, type, req, val, idx, data, len, timeout_ms);
}
int x4d_usb_clear_halt(X4dUsb* u, uint8_t addr) { return u->ops->clear_halt(u->impl, addr); }
void x4d_usb_abort(X4dUsb* u) { u->ops->abort(u->impl); }
void x4d_usb_sync(X4dUsb* u, void (*fn)(void*), void* ctx) { u->ops->sync(u->impl, fn, ctx); }

X4dXfer* x4d_xfer_new(X4dUsb* u, uint8_t addr, uint32_t length, X4dXferDone done, void* ctx) {
    X4dXfer* x = calloc(1, sizeof *x);
    x->u = u;
    x->done = done;
    x->ctx = ctx;
    x->xi = u->ops->xfer_new(u->impl, x, addr, length);
    if (!x->xi) {
        free(x);
        return NULL;
    }
    return x;
}
uint8_t* x4d_xfer_buf(X4dXfer* x) { return x->u->ops->xfer_buf(x->xi); }
int x4d_xfer_submit(X4dXfer* x) { return x->u->ops->xfer_submit(x->xi); }
void x4d_xfer_free(X4dXfer* x) {
    if (!x) return;
    x->u->ops->xfer_free(x->xi);
    free(x);
}
void x4d_xfer_complete(X4dXfer* x, int status, uint32_t bytes, uint64_t host_time) { x->done(x->ctx, x, status, bytes, host_time); }
