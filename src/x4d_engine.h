// Xone:4D streaming engine for macOS: handshake, 8 channels in and out, device clock, MIDI. One instance.
// The mixer paces both directions itself; the engine streams (silence if nobody plays) for as long as it is started,
// so that MIDI works without audio and a client can start without waiting for the handshake.
#ifndef X4D_ENGINE_H
#define X4D_ENGINE_H
#include <stdint.h>

#include "x4d_usb.h"

#define X4D_CH 8                 // USB 1..8 in both directions (four stereo pairs)
#define X4D_RING 16384           // frames, power of two
#define X4D_ZTS_PERIOD 4096      // frames between two zero time stamps

typedef struct {
    int out_transfers;           // 2..32 playback requests in flight
    int out_frames;              // frames per playback request: multiple of 20, 20..200
    int in_transfers;            // 2..32 capture requests in flight
    int in_bytes;                // bytes per capture request: multiple of 1024, 1024..4096 (64 bytes = 1 frame)
} X4dTuning;                     // a field that is 0 or out of range keeps its default

typedef struct { int backend; X4dTuning tuning; } X4dConfig;      // backend: X4D_BACKEND_*

typedef struct {
    int running, lost;
    uint32_t rate;
    uint64_t in_frames, out_frames;
    uint32_t in_cb, out_cb, midi_cb, in_bad, out_bad;
    uint32_t dev_underruns;      // playback completions that came later than everything queued could last
    uint32_t out_resync;         // playback position moved while a client was playing
    uint32_t out_late;           // frames sent as silence because the client had not written them yet
    uint32_t in_gap;             // frames a client read before they had arrived
    uint32_t clock_resets;
    uint32_t recoveries;         // stream restarts after the capture side had stopped
    int realtime;                // 1: USB completions are handled on a real-time thread
    float max_in_gap_ms;         // longest pause between two capture completions since the previous x4d_stats call
    uint32_t midi_in_msgs, midi_in_dropped, midi_out_bytes;
    double measured_rate;        // device frames per second of host time (clock model)
    float in_peak[X4D_CH], out_peak[X4D_CH];      // since the previous x4d_stats call
    uint8_t firmware[3], status;
} X4dStats;

typedef struct { uint64_t host_time; uint8_t len, b[3]; } X4dMidiEvent;

enum { X4D_OK = 0, X4D_NOT_FOUND = -1, X4D_BUSY = -2, X4D_NO_OPEN = -3, X4D_BAD_DESC = -4, X4D_HANDSHAKE = -5,
       X4D_NO_MEMORY = -6, X4D_NO_STREAM = -7, X4D_BAD_RATE = -8 };

void x4d_default_tuning(X4dTuning* t, int realtime);
// Opens the mixer, sets the rate (44100 or 48000) and starts streaming. Blocks about 0.8 s. lost() is called once,
// on some thread, when the device goes away or stops answering; the owner then calls x4d_stop().
int x4d_start(uint32_t rate, const X4dConfig* cfg, X4dLog log, void (*lost)(void));
void x4d_stop(void);
int x4d_running(void);
uint32_t x4d_rate(void);
// Changes the rate while started (no client may be doing I/O). Blocks about 0.8 s.
int x4d_set_rate(uint32_t rate);
// Call every second or two while started (never on the USB thread): restarts the stream if no capture data has arrived
// since the previous call; after three failed restarts lost() is called.
void x4d_health(void);
void x4d_debug_abort(void);              // tests only: takes all requests back, as the system does on sleep
void x4d_stats(X4dStats* s);             // resets the peaks and max_in_gap_ms
void x4d_stats_peek(X4dStats* s);        // resets nothing

// ---- the client side (the HAL's I/O thread). Sample time 0 is the moment of x4d_io_begin. ----------------------
void x4d_io_begin(void);
void x4d_io_end(void);
void x4d_zero_timestamp(double* sample_time, uint64_t* host_time);
void x4d_write(int64_t sample_time, const float* interleaved, uint32_t frames);      // X4D_CH channels
void x4d_read(int64_t sample_time, float* interleaved, uint32_t frames);
int x4d_out_latency(void);       // frames between "written" and "leaves the host"
int x4d_in_latency(void);
int x4d_out_safety(void);        // frames the client must write ahead of / read behind the current position
int x4d_in_safety(void);

// ---- MIDI (any thread, one reader and one writer at a time) ----------------------------------------------------
int x4d_midi_send(const uint8_t* bytes, int n);             // raw MIDI bytes; 1 = queued, 0 = queue full
int x4d_midi_recv(X4dMidiEvent* ev, int max);               // complete messages with the host time of their arrival
void x4d_midi_notify(void (*fn)(void));                     // called (USB thread) for every message that arrives
#endif
