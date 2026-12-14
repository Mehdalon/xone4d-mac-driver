// USB access for the Xone:4D on macOS, user space: no kernel extension, no third-party library.
// Two back ends behind one interface:
//   "IOUSBLib"   IOKit's classic USB user client. Completions are delivered on a run loop of our own thread, which is
//                made real-time. Preferred.
//   "IOUSBHost"  IOUSBHost.framework. Completions arrive on a dispatch queue (not real-time). Fallback.
// Only the two vendor interfaces are opened. The device itself is never captured and never reset (the 4D does not
// come back from a USB reset without a power cycle).
#ifndef X4D_USB_H
#define X4D_USB_H
#include <stddef.h>
#include <stdint.h>

#include "xone4d_proto.h"

typedef struct X4dUsb X4dUsb;
typedef struct X4dXfer X4dXfer;

// Called on the USB thread (one thread or serial queue for all completions). status 0 = ok, else an IOReturn code.
typedef void (*X4dXferDone)(void* ctx, X4dXfer* x, int status, uint32_t bytes, uint64_t host_time);
typedef void (*X4dLog)(const char* line);

enum { X4D_USB_OK = 0, X4D_USB_NOT_FOUND = -1, X4D_USB_BUSY = -2, X4D_USB_FAILED = -3 };
enum { X4D_BACKEND_AUTO, X4D_BACKEND_LIB, X4D_BACKEND_HOST };

// 1 if a 0a4a:ff4d device with both interfaces is on the bus (does not open anything)
int x4d_usb_present(void);

// Opens interface 0 and 1 of the first 0a4a:ff4d. gone() is called once (USB thread) when the system reports the
// device as terminated. backend AUTO: IOUSBLib, and IOUSBHost if that cannot open the interfaces.
int x4d_usb_open(X4dUsb** out, int backend, X4dLog log, void (*gone)(void* ctx), void* ctx);
// Aborts all I/O and closes. Safe from any thread except the USB thread.
void x4d_usb_close(X4dUsb* u);
const char* x4d_usb_backend(X4dUsb* u);
int x4d_usb_realtime(X4dUsb* u);                       // 1: completions run on a real-time thread

// Alternate setting 1 on both interfaces (SET_INTERFACE is sent even if it is already selected), then the three
// endpoints as the system knows them. Earlier pipes and transfers of this handle are invalid afterwards.
int x4d_usb_select(X4dUsb* u, XoneEps* eps);
// bytes moved or -1. Synchronous: never call on the USB thread.
int x4d_usb_control(X4dUsb* u, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len, int timeout_ms);
int x4d_usb_clear_halt(X4dUsb* u, uint8_t addr);       // CLEAR_FEATURE(ENDPOINT_HALT) and the host's data toggle
void x4d_usb_abort(X4dUsb* u);                         // all pipes; requests in flight complete with "aborted"

// One buffer for requests of exactly `length` bytes on the endpoint `addr`.
X4dXfer* x4d_xfer_new(X4dUsb* u, uint8_t addr, uint32_t length, X4dXferDone done, void* ctx);
uint8_t* x4d_xfer_buf(X4dXfer* x);
int x4d_xfer_submit(X4dXfer* x);                       // 0 = queued; any thread
void x4d_xfer_free(X4dXfer* x);                        // only when it is not in flight

// runs fn on the USB thread and waits
void x4d_usb_sync(X4dUsb* u, void (*fn)(void* ctx), void* ctx);

// ---- for the back ends ------------------------------------------------------------------------------------------
typedef struct {
    const char* name;
    int (*open)(void** impl, X4dLog log, void (*gone)(void*), void* ctx);
    void (*close)(void* impl);
    int (*realtime)(void* impl);
    int (*select)(void* impl, XoneEps* eps);
    int (*control)(void* impl, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len, int timeout_ms);
    int (*clear_halt)(void* impl, uint8_t addr);
    void (*abort)(void* impl);
    void* (*xfer_new)(void* impl, X4dXfer* owner, uint8_t addr, uint32_t length);
    uint8_t* (*xfer_buf)(void* xi);
    int (*xfer_submit)(void* xi);
    void (*xfer_free)(void* xi);
    void (*sync)(void* impl, void (*fn)(void*), void* ctx);
} X4dUsbOps;
extern const X4dUsbOps x4d_usb_lib_ops, x4d_usb_host_ops;
// the back end calls this on its USB thread when a request made with x4d_xfer_submit is complete
void x4d_xfer_complete(X4dXfer* owner, int status, uint32_t bytes, uint64_t host_time);
// the IOUSBHostInterface nub number n of the mixer (retained; caller releases with IOObjectRelease), or 0
unsigned int x4d_usb_find_interface(int n);
#endif
