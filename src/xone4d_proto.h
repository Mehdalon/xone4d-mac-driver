// Allen & Heath Xone:4D (0A4A:FF4D), Ploytec protocol: pure functions, no USB, no platform.
// Derived from Ozzy (MIT, (c) 2024 Marcel Bierling), see ../LICENSE.
#ifndef XONE4D_PROTO_H
#define XONE4D_PROTO_H
#include <stdint.h>

#define XONE_VID 0x0A4A
#ifndef XONE_PID                     // tests build with another number to see the driver without a mixer
#define XONE_PID 0xFF4D
#endif
#define XONE_RATE 48000             // default; the macOS engine also runs 44100
#define XONE_OUT_FRAME 48            // wire bytes per output frame
#define XONE_IN_FRAME 64             // wire bytes per input frame
#define XONE_MAX_CH 10               // 8 as Ozzy uses the 4D; 10 (with S/PDIF) is untested
#define XONE_SUB_FRAMES 10           // frames per output sub-packet
#define XONE_IN_SUB 512              // input sub-packet: 8 frames
#define XONE_MIDI_IDLE 0xFD
#define XONE_MIDI_CTL_IDLE 0xFF

// one frame; samples are 24 bit signed in the low bits
void xone_encode_frame(uint8_t out[XONE_OUT_FRAME], const int32_t* s, int nch);
void xone_decode_frame(int32_t* s, const uint8_t in[XONE_IN_FRAME], int nch);

// output layout, chosen by wMaxPacketSize of the PCM OUT endpoint: <= 512 "bulk" (512 byte sub-packets), else 482
int xone_sub_size(int mps);
int xone_frame_offset(int mps, int frame);       // byte offset of frame number `frame` of a run of sub-packets
int xone_midi_offset(int mps, int sub);          // MIDI slot of sub-packet `sub`; the control byte follows it
void xone_out_init(uint8_t* buf, int mps, int subs);     // silence, idle MIDI and control bytes

void xone_rate_bytes(uint32_t rate, uint8_t b[3]);
uint32_t xone_rate_value(const uint8_t b[3]);
uint16_t xone_confirm_wvalue(uint8_t status);    // status | 0x30, sign extended

typedef struct { uint8_t addr, type; uint16_t mps; } XoneEp;       // type: 1 isochronous, 2 bulk, 3 interrupt
typedef struct { XoneEp pcm_out, pcm_in, midi_in; int n_if; } XoneEps;
// Reads a raw configuration descriptor (alternate setting 1 of interfaces 0 and 1). 0 = all three endpoints found.
int xone_parse_config(const uint8_t* d, int len, XoneEps* e, void (*line)(void*, const char*), void* ctx);
#endif
