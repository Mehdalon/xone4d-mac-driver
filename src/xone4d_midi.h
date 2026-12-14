// MIDI of the Xone:4D: raw bytes (not USB-MIDI packets), 0xFD = empty slot. In: one frame per transfer. Out: one byte
// per output sub-packet, paced to 2500 byte/s. Framing from Ozzy (MIT), see ../LICENSE.
#ifndef XONE4D_MIDI_H
#define XONE4D_MIDI_H
#include <stdint.h>

typedef struct { uint8_t status, d1, d2; } XoneMsg;
typedef struct { uint8_t status, d[2]; int have, sysex; } XoneParser;

// feeds one byte; 1: *out is a complete message (real time bytes come out at once)
int xone_midi_byte(XoneParser* p, uint8_t b, XoneMsg* out);
// the MIDI bytes of one MIDI IN transfer at 44.1/48 kHz: 4 slots, then a control byte that is not MIDI
int xone_midi_frame(const uint8_t* frame, int len, uint8_t out[4]);

#define XONE_RING 256            // power of two
typedef struct { XoneMsg m[XONE_RING]; uint32_t w, r, dropped; } XoneMsgRing;      // one writer, one reader
typedef struct { uint8_t b[XONE_RING]; uint32_t w, r; uint32_t acc; } XoneOut;
void xone_ring_put(XoneMsgRing* q, XoneMsg m);
int xone_ring_get(XoneMsgRing* q, XoneMsg* m);
int xone_out_put(XoneOut* o, const uint8_t* b, int n);      // all or nothing; 1 = taken
uint8_t xone_out_slot(XoneOut* o, uint32_t rate);           // once per output sub-packet, in order: the byte to send
#endif
