// The CoreMIDI side of the Xone:4D: two virtual sources and one virtual destination, fed through a transport.
//   source      "Xone:4D"        everything the mixer sends: controls and MIDI clock
//   source      "Xone:4D Clock"  only the real-time messages (clock F8, start FA, continue FB, stop FC)
//   destination "Xone:4D"        to the mixer: note on/off for the LEDs
// The transport is the audio device's custom properties (the agent) or the plug-in called directly (test harness).
#ifndef X4D_MIDI_BRIDGE_H
#define X4D_MIDI_BRIDGE_H
#include "x4d_shared.h"

typedef struct {
    void* ctx;
    int (*recv)(void* ctx, X4dMidiWire* ev, int max);         // messages taken from the driver's queue, 0 if none
    int (*send)(void* ctx, const uint8_t* bytes, int n);      // 1 = taken
} X4dBridgeTransport;

typedef struct { unsigned in_msgs, clock_msgs, out_bytes, out_refused; } X4dBridgeStats;

int x4d_bridge_start(const X4dBridgeTransport* t);            // 0 = the three ports exist
void x4d_bridge_pump(void);                                   // call when the driver says MIDI has arrived (any one thread)
void x4d_bridge_stop(void);                                   // the ports disappear
void x4d_bridge_stats(X4dBridgeStats* s);
#endif
