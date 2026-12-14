// Back end "IOUSBHost": IOUSBHost.framework (macOS 10.15 and later). See x4d_usb.h.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/IOMessage.h>
#import <IOUSBHost/IOUSBHost.h>
#import <mach/mach_time.h>

#include "x4d_usb.h"

@interface X4dHost : NSObject {
@public
    IOUSBHostInterface* ifc[2];
    dispatch_queue_t queue;
    NSMutableDictionary<NSNumber*, IOUSBHostPipe*>* pipes;       // by endpoint address
    X4dLog log;
    void (*gone)(void*);
    void* gone_ctx;
    int gone_sent;
}
@end
@implementation X4dHost
@end

@interface X4dHostXfer : NSObject {
@public
    IOUSBHostPipe* pipe;
    NSMutableData* data;
    IOUSBHostCompletionHandler handler;
}
@end
@implementation X4dHostXfer
@end

#define U(p) ((__bridge X4dHost*)(p))
#define X(p) ((__bridge X4dHostXfer*)(p))

static void say(X4dHost* u, NSString* s) {
    if (u->log) u->log(s.UTF8String);
}

static void h_close(void* impl);

static int h_open(void** impl, X4dLog log, void (*gone)(void*), void* ctx) {
    @autoreleasepool {
        X4dHost* u = [X4dHost new];
        u->log = log;
        u->gone = gone;
        u->gone_ctx = ctx;
        u->pipes = [NSMutableDictionary new];
        u->queue = dispatch_queue_create("xone4d.usb", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        __weak X4dHost* weak = u;
        for (int i = 0; i < 2; i++) {
            io_service_t s = x4d_usb_find_interface(i);
            NSError* e = nil;
            if (s)
                u->ifc[i] = [[IOUSBHostInterface alloc] initWithIOService:s
                                                                  options:IOUSBHostObjectInitOptionsNone
                                                                    queue:u->queue
                                                                    error:&e
                                                          interestHandler:^(IOUSBHostObject* o, uint32_t type, void* arg) {
                                                              (void)o;
                                                              (void)arg;
                                                              X4dHost* me = weak;
                                                              if (type == kIOMessageServiceIsTerminated && me && !me->gone_sent && me->gone) {
                                                                  me->gone_sent = 1;
                                                                  me->gone(me->gone_ctx);
                                                              }
                                                          }];
            if (s) IOObjectRelease(s);
            if (!u->ifc[i]) {
                if (s) say(u, [NSString stringWithFormat:@"usb (IOUSBHost): open interface %d failed: 0x%08x", i, (unsigned)e.code]);
                for (int k = 0; k < i; k++) [u->ifc[k] destroy];
                return !s ? X4D_USB_NOT_FOUND : (IOReturn)e.code == kIOReturnExclusiveAccess ? X4D_USB_BUSY : X4D_USB_FAILED;
            }
        }
        *impl = (void*)CFBridgingRetain(u);
        return X4D_USB_OK;
    }
}

static void h_abort(void* impl) {
    @autoreleasepool {
        X4dHost* u = U(impl);
        for (IOUSBHostPipe* p in u->pipes.allValues) [p abortWithOption:IOUSBHostAbortOptionSynchronous error:nil];
        dispatch_sync(u->queue, ^{});
    }
}

static void h_close(void* impl) {
    @autoreleasepool {
        h_abort(impl);
        X4dHost* u = CFBridgingRelease(impl);
        u->gone = NULL;
        [u->pipes removeAllObjects];
        for (int i = 1; i >= 0; i--) [u->ifc[i] destroy];
        dispatch_sync(u->queue, ^{});
    }
}

static int h_realtime(void* impl) { (void)impl; return 0; }

static int h_select(void* impl, XoneEps* eps) {
    @autoreleasepool {
        X4dHost* u = U(impl);
        [u->pipes removeAllObjects];
        const IOUSBConfigurationDescriptor* cd = u->ifc[0].configurationDescriptor;
        if (!cd || xone_parse_config((const uint8_t*)cd, cd->wTotalLength, eps, NULL, NULL)) return -1;
        for (int i = 0; i < 2; i++) {
            NSError* e = nil;
            if (![u->ifc[i] selectAlternateSetting:1 error:&e]) {
                say(u, [NSString stringWithFormat:@"usb (IOUSBHost): interface %d alternate setting 1 failed: 0x%08x", i, (unsigned)e.code]);
                return -1;
            }
        }
        const uint8_t addr[3] = {eps->pcm_out.addr, eps->midi_in.addr, eps->pcm_in.addr};
        for (int i = 0; i < 3; i++) {
            NSError* e = nil;
            IOUSBHostPipe* p = [u->ifc[i == 2 ? 1 : 0] copyPipeWithAddress:addr[i] error:&e];
            if (!p) {
                say(u, [NSString stringWithFormat:@"usb (IOUSBHost): no pipe 0x%02x: 0x%08x", addr[i], (unsigned)e.code]);
                return -1;
            }
            u->pipes[@(addr[i])] = p;
        }
        return 0;
    }
}

static int h_control(void* impl, uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len, int timeout_ms) {
    @autoreleasepool {
        X4dHost* u = U(impl);
        IOUSBDeviceRequest r = {type, req, val, idx, len};
        NSMutableData* d = len ? [NSMutableData dataWithLength:len] : nil;
        if (len && !(type & 0x80)) memcpy(d.mutableBytes, data, len);
        NSUInteger moved = 0;
        NSError* e = nil;
        if (![u->ifc[0] sendDeviceRequest:r data:d bytesTransferred:&moved completionTimeout:timeout_ms / 1000.0 error:&e]) {
            say(u, [NSString stringWithFormat:@"usb (IOUSBHost): request %02x %02x failed: 0x%08x", type, req, (unsigned)e.code]);
            return -1;
        }
        if (len && (type & 0x80)) memcpy(data, d.bytes, moved < len ? moved : len);
        return (int)moved;
    }
}

// An explicit CLEAR_FEATURE(ENDPOINT_HALT) through sendDeviceRequest is refused by the framework
// (kIOReturnNotPermitted, measured on macOS 15.7); clearStall is the only way, and the 4D starts streaming after it.
static int h_clear_halt(void* impl, uint8_t addr) {
    @autoreleasepool {
        X4dHost* u = U(impl);
        NSError* e = nil;
        if ([u->pipes[@(addr)] clearStallWithError:&e]) return 0;
        say(u, [NSString stringWithFormat:@"usb (IOUSBHost): clear stall 0x%02x failed: 0x%08x", addr, (unsigned)e.code]);
        return -1;
    }
}

static void* h_xfer_new(void* impl, X4dXfer* owner, uint8_t addr, uint32_t length) {
    @autoreleasepool {
        X4dHost* u = U(impl);
        X4dHostXfer* x = [X4dHostXfer new];
        NSError* e = nil;
        x->pipe = u->pipes[@(addr)];
        x->data = x->pipe ? [u->ifc[0] ioDataWithCapacity:length error:&e] : nil;      // its length is fixed
        if (!x->data || x->data.length != length) return NULL;
        x->handler = ^(IOReturn status, NSUInteger bytes) { x4d_xfer_complete(owner, (int)status, (uint32_t)bytes, mach_absolute_time()); };
        return (void*)CFBridgingRetain(x);
    }
}
static uint8_t* h_xfer_buf(void* xi) { return (uint8_t*)X(xi)->data.mutableBytes; }
static int h_xfer_submit(void* xi) {
    @autoreleasepool {
        X4dHostXfer* x = X(xi);
        NSError* e = nil;
        // timeout 0: the framework demands it for interrupt pipes
        return [x->pipe enqueueIORequestWithData:x->data completionTimeout:0 error:&e completionHandler:x->handler] ? 0 : (e.code ? (int)e.code : -1);
    }
}
static void h_xfer_free(void* xi) {
    X4dHostXfer* x = CFBridgingRelease(xi);
    x->handler = nil;
    x->pipe = nil;
}
static void h_sync(void* impl, void (*fn)(void*), void* ctx) { dispatch_sync(U(impl)->queue, ^{ fn(ctx); }); }

const X4dUsbOps x4d_usb_host_ops = {"IOUSBHost", h_open, h_close, h_realtime, h_select, h_control, h_clear_halt, h_abort,
                                    h_xfer_new, h_xfer_buf, h_xfer_submit, h_xfer_free, h_sync};
