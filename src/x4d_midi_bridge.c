// See x4d_midi_bridge.h.
#include "x4d_midi_bridge.h"

#include <CoreMIDI/CoreMIDI.h>
#include <pthread.h>
#include <string.h>

static X4dBridgeTransport tr;
static MIDIClientRef client;
static MIDIEndpointRef src_all, src_clock, dst;
static X4dBridgeStats st;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void describe(MIDIEndpointRef e, SInt32 unique_id) {
    MIDIObjectSetStringProperty(e, kMIDIPropertyManufacturer, CFSTR("Allen & Heath"));
    MIDIObjectSetStringProperty(e, kMIDIPropertyModel, CFSTR("Xone:4D"));
    MIDIObjectSetIntegerProperty(e, kMIDIPropertyUniqueID, unique_id);      // fixed, so that programs find their mapping again
}

int x4d_bridge_start(const X4dBridgeTransport* t) {
    pthread_mutex_lock(&lock);
    int rc = -1;
    if (!client) {
        tr = *t;
        memset(&st, 0, sizeof st);
        if (MIDIClientCreate(CFSTR("Xone:4D"), NULL, NULL, &client) == noErr) {
            OSStatus a = MIDISourceCreate(client, CFSTR("Xone:4D"), &src_all);
            OSStatus b = MIDISourceCreate(client, CFSTR("Xone:4D Clock"), &src_clock);
            OSStatus c = MIDIDestinationCreateWithBlock(client, CFSTR("Xone:4D"), &dst, ^(const MIDIPacketList* list, void* ref) {
                (void)ref;
                const MIDIPacket* p = &list->packet[0];
                for (UInt32 i = 0; i < list->numPackets; i++, p = MIDIPacketNext(p)) {
                    if (tr.send && tr.send(tr.ctx, p->data, p->length)) st.out_bytes += p->length;
                    else st.out_refused += p->length;
                }
            });
            if (a == noErr && b == noErr && c == noErr) {
                describe(src_all, 0x58344401);
                describe(src_clock, 0x58344402);
                describe(dst, 0x58344403);
                rc = 0;
            } else {
                MIDIClientDispose(client);
                client = 0;
            }
        }
    } else rc = 0;
    pthread_mutex_unlock(&lock);
    return rc;
}

void x4d_bridge_pump(void) {
    pthread_mutex_lock(&lock);
    X4dMidiWire ev[256];
    int n;
    while (client && tr.recv && (n = tr.recv(tr.ctx, ev, 256)) > 0) {
        Byte all_buf[256 * 16 + 16], clk_buf[256 * 16 + 16];
        MIDIPacketList *all = (MIDIPacketList*)all_buf, *clk = (MIDIPacketList*)clk_buf;
        MIDIPacket *pa = MIDIPacketListInit(all), *pc = MIDIPacketListInit(clk);
        int clocks = 0;
        for (int i = 0; i < n; i++) {
            if (ev[i].len < 1 || ev[i].len > 3) continue;
            // the time stamp is the arrival at the USB thread, so the receiver sees the mixer's timing, not ours
            pa = MIDIPacketListAdd(all, sizeof all_buf, pa, ev[i].host_time, ev[i].len, ev[i].b);
            st.in_msgs++;
            if (ev[i].b[0] >= 0xF8) {
                pc = MIDIPacketListAdd(clk, sizeof clk_buf, pc, ev[i].host_time, ev[i].len, ev[i].b);
                clocks++;
                st.clock_msgs++;
            }
        }
        if (all->numPackets) MIDIReceived(src_all, all);
        if (clocks) MIDIReceived(src_clock, clk);
        if (n < 256) break;
    }
    pthread_mutex_unlock(&lock);
}

void x4d_bridge_stop(void) {
    pthread_mutex_lock(&lock);
    if (client) {
        MIDIEndpointDispose(src_all);
        MIDIEndpointDispose(src_clock);
        MIDIEndpointDispose(dst);
        MIDIClientDispose(client);
        client = 0;
    }
    pthread_mutex_unlock(&lock);
}

void x4d_bridge_stats(X4dBridgeStats* s) { *s = st; }
