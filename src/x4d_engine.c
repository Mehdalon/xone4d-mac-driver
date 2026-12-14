// See x4d_engine.h. USB sequence after Ozzy's ploytec_handshake.c / ploytec_engine.c (MIT, see ../LICENSE), in the
// order that was measured to work with firmware 1.4.1: both interfaces to alternate setting 1 first, then the requests.
#include "x4d_engine.h"

#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xone4d_midi.h"
#include "xone4d_proto.h"

#define SLOTS 32
#define MIDI_SLOTS 2
#define IN_BYTES 4096
#define MASK (X4D_RING - 1)
#define MIDI_Q 1024                    // power of two
#define TMO 500
#define RESYNC_FRAMES 96               // slack before playback counts as fallen behind and skips ahead
#define IO_ABORTED 0xE00002EB          // kIOReturnAborted
#define IO_NO_DEVICE 0xE00002C0
#define IO_NOT_RESPONDING 0xE00002ED

typedef struct { uint8_t kind, fly; } Slot;     // kind 0 playback, 1 capture, 2 MIDI
typedef struct { uint64_t f0; double t0, tpf; int valid; } Clock;      // frame f0 arrived at t0 (ticks since epoch)

static pthread_mutex_t ctl = PTHREAD_MUTEX_INITIALIZER;      // start / stop / rate change
static struct {
    X4dUsb* usb;
    X4dLog log;
    void (*lost_cb)(void);
    XoneEps ep;
    X4dTuning tun;
    uint32_t rate;
    int subs;
    _Atomic int running, stopping, lost, lost_sent, io_on, pending, recovering;
    int err_row[3], recover_fails;
    X4dXfer *out_t[SLOTS], *in_t[SLOTS], *midi_t[MIDI_SLOTS];
    Slot out_s[SLOTS], in_s[SLOTS], midi_s[MIDI_SLOTS];
    uint64_t epoch, t_last_in, t_last_out;
    // clock: written on the USB queue, published for the I/O thread
    Clock clk;
    uint32_t clk_blocks, blk_n;
    double blk_min;
    _Atomic uint32_t clk_seq;
    Clock clk_pub;
    // audio
    _Atomic uint64_t in_abs;            // capture frames received since start
    _Atomic uint64_t out_wend;          // client: one past the last frame written
    int64_t rd;                         // playback: next frame to send
    int rd_valid;
    _Atomic int64_t base;               // frame number of sample time 0
    int64_t zts_n;
    uint64_t zts_host;
    int zts_valid;
    X4dStats st;
    // MIDI
    XoneParser parser;
    XoneOut midi_out;
    uint64_t health_last;
    int slow_said;
} g;
// What a restart must not pull from under the I/O thread and the MIDI reader: never cleared.
static struct {
    double tps;                         // host ticks per second
    X4dMidiEvent midi_in[MIDI_Q];
    _Atomic uint32_t mi_w, mi_r;
    void (*midi_notify)(void);
} P;
static float out_ring[X4D_RING][X4D_CH], in_ring[X4D_RING][X4D_CH];

static void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char* fmt, ...) {
    if (!g.log) return;
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    g.log(b);
}
static void nap(int ms) { usleep((useconds_t)ms * 1000); }

// With a real-time USB thread little needs to be queued. Without one (completions on a dispatch queue) they may come
// 10 ms and more late on a busy machine, so much more is kept in flight, at the price of playback latency.
void x4d_default_tuning(X4dTuning* t, int realtime) { *t = realtime ? (X4dTuning){3, 40, 16, 1024} : (X4dTuning){4, 200, 32, 2048}; }

// ---- clock ------------------------------------------------------------------------------------------------------

static void clock_publish(void) {
    atomic_fetch_add_explicit(&g.clk_seq, 1, memory_order_acq_rel);
    g.clk_pub = g.clk;
    atomic_fetch_add_explicit(&g.clk_seq, 1, memory_order_acq_rel);
}
static Clock clock_get(void) {
    Clock c;
    uint32_t a, b;
    do {
        a = atomic_load_explicit(&g.clk_seq, memory_order_acquire);
        c = g.clk_pub;
        b = atomic_load_explicit(&g.clk_seq, memory_order_acquire);
    } while (a != b || (a & 1));
    return c;
}
static double clock_frames(const Clock* c, uint64_t host) { return (double)c->f0 + ((double)(int64_t)(host - g.epoch) - c->t0) / c->tpf; }
static double clock_time(const Clock* c, double frame) { return c->t0 + (frame - (double)c->f0) * c->tpf; }

// A delay-locked loop over the arrival times of the capture requests: n more frames arrived at host time t.
// Arrivals are never early, only late (the mixer hands data over in bursts, the thread may wake late), so the loop
// follows the earliest arrival of each block of 100 ms (20 ms while settling): the line "frame -> earliest host time".
static void clock_update(uint32_t n, uint64_t t) {
    double h = (double)(int64_t)(t - g.epoch), nominal = P.tps / g.rate;
    uint64_t f = atomic_load_explicit(&g.in_abs, memory_order_relaxed);
    if (!g.clk.valid) {
        g.clk = (Clock){f, h, nominal, 1};
        g.clk_blocks = 0;
        g.blk_n = 0;
        clock_publish();
        return;
    }
    double e = h - clock_time(&g.clk, (double)f);
    if (!g.blk_n || e < g.blk_min) g.blk_min = e;
    g.blk_n += n;
    int settling = g.clk_blocks < 150;                        // 3 s
    if (g.blk_n < g.rate / (settling ? 50 : 10)) return;
    if (fabs(g.blk_min) > 0.05 * P.tps) {                     // a stall of the host or of the stream: start again
        g.clk = (Clock){f, h, nominal, 1};
        g.clk_blocks = 0;
        g.st.clock_resets++;
    } else {
        double w = 2 * M_PI * (settling ? 2.0 : 0.2) * g.blk_n / g.rate;
        double t0 = clock_time(&g.clk, (double)f) + 1.41421356 * w * g.blk_min;
        g.clk.tpf += w * w * g.blk_min / g.blk_n;
        if (g.clk.tpf < nominal * 0.998) g.clk.tpf = nominal * 0.998;
        if (g.clk.tpf > nominal * 1.002) g.clk.tpf = nominal * 1.002;
        g.clk.t0 = t0;
        g.clk.f0 = f;
        g.clk_blocks++;
    }
    g.blk_n = 0;
    clock_publish();
}

// ---- audio ------------------------------------------------------------------------------------------------------

static int32_t s24(float v) {
    v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v == v ? v : 0.0f;
    return (int32_t)(v * 8388607.0f);
}

static void fill_out(X4dXfer* x, uint64_t now) {
    int mps = g.ep.pcm_out.mps, n = g.tun.out_frames;
    uint8_t* buf = x4d_xfer_buf(x);
    xone_out_init(buf, mps, g.subs);
    uint64_t wend = atomic_load_explicit(&g.out_wend, memory_order_acquire);
    // a client is playing: I/O is on and it has written something since
    int play = atomic_load_explicit(&g.io_on, memory_order_acquire) && g.clk.valid && wend != (uint64_t)atomic_load_explicit(&g.base, memory_order_relaxed);
    if (play) {
        // Everything before "now" has been written by the client (it writes at least its safety offset ahead).
        int64_t want = (int64_t)clock_frames(&g.clk, now) - n;
        if (!g.rd_valid || want - g.rd > (int64_t)g.tun.out_transfers * n + RESYNC_FRAMES) {       // the mixer ran dry: catch up
            if (g.rd_valid) g.st.out_resync++;
            g.rd = want;
            g.rd_valid = 1;
        }
        if ((uint64_t)g.rd + (uint64_t)n > wend) {            // not written yet: silence, and wait for the client
            g.st.out_late += (uint32_t)n;
            play = 0;
        } else if ((uint64_t)g.rd + X4D_RING < wend) play = 0;   // overwritten long ago (cannot happen)
    } else g.rd_valid = 0;
    if (play) {
        for (int f = 0; f < n; f++) {
            const float* r = out_ring[(uint64_t)(g.rd + f) & MASK];
            int32_t s[XONE_MAX_CH] = {0};
            for (int c = 0; c < X4D_CH; c++) {
                s[c] = s24(r[c]);
                float a = fabsf(r[c]);
                if (a > g.st.out_peak[c]) g.st.out_peak[c] = a;
            }
            xone_encode_frame(buf + xone_frame_offset(mps, f), s, X4D_CH);
        }
        g.rd += n;
    }
    for (int k = 0; k < g.subs; k++) {
        uint8_t b = xone_out_slot(&g.midi_out, g.rate);
        buf[xone_midi_offset(mps, k)] = b;
        if (b != XONE_MIDI_IDLE) g.st.midi_out_bytes++;
    }
    g.st.out_frames += (uint64_t)n;
}

static uint32_t take_in(const uint8_t* p, uint32_t len) {
    uint64_t f = atomic_load_explicit(&g.in_abs, memory_order_relaxed);
    uint32_t n = 0;
    for (uint32_t off = 0; off + XONE_IN_SUB <= len; off += XONE_IN_SUB)
        for (int k = 0; k < XONE_IN_SUB / XONE_IN_FRAME; k++, n++) {
            int32_t s[XONE_MAX_CH];
            xone_decode_frame(s, p + off + k * XONE_IN_FRAME, X4D_CH);
            float* r = in_ring[(f + n) & MASK];
            for (int c = 0; c < X4D_CH; c++) {
                r[c] = (float)s[c] / 8388608.0f;
                float a = fabsf(r[c]);
                if (a > g.st.in_peak[c]) g.st.in_peak[c] = a;
            }
        }
    atomic_store_explicit(&g.in_abs, f + n, memory_order_release);
    g.st.in_frames = f + n;
    return n;
}

// ---- transfers --------------------------------------------------------------------------------------------------
// Several requests are always in flight on each pipe: the mixer drops capture data and plays gaps as soon as it finds
// an endpoint without a request for more than a few hundred microseconds (measured with one request at a time).

static void recover_async(void* c);
static void kick_recover(void) {
    if (!atomic_exchange(&g.recovering, 1)) dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), NULL, recover_async);
}
static void lost_async(void* c) {
    (void)c;
    if (g.lost_cb) g.lost_cb();
}
static void set_lost(const char* why, int status) {
    if (atomic_exchange(&g.lost, 1)) return;
    say("xone4d: device lost (%s, 0x%08x)", why, (unsigned)status);
    if (!atomic_exchange(&g.lost_sent, 1)) dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), NULL, lost_async);
}
static void on_gone(void* c) { (void)c; set_lost("removed", 0); }

// after a completion: hand the request back to the system, or give it up
static void again(X4dXfer* x, Slot* s, int status, uint32_t* bad) {
    if (status != 0 && (uint32_t)status != IO_ABORTED) {
        (*bad)++;
        if ((uint32_t)status == IO_NO_DEVICE || (uint32_t)status == IO_NOT_RESPONDING || ++g.err_row[s->kind] > 100) set_lost("transfer error", status);
    } else if (status == 0) g.err_row[s->kind] = 0;
    // aborted, but not by us: the system took the requests back (sleep, a bus event). Without a restart nothing would
    // ever be in flight again.
    else if (!atomic_load(&g.stopping) && !atomic_load(&g.lost) && atomic_load(&g.running)) kick_recover();
    if ((uint32_t)status != IO_ABORTED && !atomic_load(&g.stopping) && !atomic_load(&g.lost) && x4d_xfer_submit(x) == 0) return;
    s->fly = 0;
    atomic_fetch_sub(&g.pending, 1);
}

static void out_done(void* c, X4dXfer* x, int status, uint32_t bytes, uint64_t t) {
    (void)bytes;
    Slot* s = c;
    g.st.out_cb++;
    if (status == 0) {
        // everything queued can last out_transfers * out_frames; a completion later than that means the mixer ran dry
        if (g.t_last_out && g.clk_blocks > 10 && (double)(t - g.t_last_out) > (double)g.tun.out_transfers * g.tun.out_frames / g.rate * P.tps) g.st.dev_underruns++;
        g.t_last_out = t;
        if (!atomic_load(&g.stopping)) fill_out(x, t);          // after an error the same data goes out again
        // watchdog: playback runs but capture has been silent for a quarter of a second
        if (g.t_last_in && t > g.t_last_in && (double)(t - g.t_last_in) > 0.25 * P.tps) kick_recover();
    }
    again(x, s, status, &g.st.out_bad);
}

static void in_done(void* c, X4dXfer* x, int status, uint32_t bytes, uint64_t t) {
    g.st.in_cb++;
    if (status == 0 && bytes > 0 && bytes <= IN_BYTES) {
        if (g.t_last_in) {
            float ms = (float)((double)(t - g.t_last_in) / P.tps * 1000);
            if (ms > g.st.max_in_gap_ms) g.st.max_in_gap_ms = ms;
        }
        g.t_last_in = t;
        uint32_t n = take_in(x4d_xfer_buf(x), bytes);
        if (n) clock_update(n, t);
    }
    again(x, c, status, &g.st.in_bad);
}

static void midi_done(void* c, X4dXfer* x, int status, uint32_t bytes, uint64_t t) {
    g.st.midi_cb++;
    if (status == 0 && bytes > 0) {
        uint8_t b[4];
        int n = xone_midi_frame(x4d_xfer_buf(x), (int)bytes, b);
        XoneMsg m;
        for (int i = 0; i < n; i++) {
            if (!xone_midi_byte(&g.parser, b[i], &m)) continue;
            uint32_t w = atomic_load_explicit(&P.mi_w, memory_order_relaxed), r = atomic_load_explicit(&P.mi_r, memory_order_acquire);
            if (w - r >= MIDI_Q) {
                g.st.midi_in_dropped++;
                continue;
            }
            uint8_t len = m.status >= 0xF8 ? 1 : (m.status & 0xE0) == 0xC0 ? 2 : 3;
            P.midi_in[w % MIDI_Q] = (X4dMidiEvent){t, len, {m.status, m.d1, m.d2}};
            atomic_store_explicit(&P.mi_w, w + 1, memory_order_release);
            g.st.midi_in_msgs++;
            if (P.midi_notify) P.midi_notify();
        }
    }
    uint32_t bad = 0;
    again(x, c, status, &bad);
}

// USB thread: hands every request to the system, capture and playback interleaved, capture first
static void start_all(void* c) {
    (void)c;
    uint64_t now = mach_absolute_time();
    g.clk.valid = 0;
    g.rd_valid = 0;
    g.t_last_in = g.t_last_out = 0;
    clock_publish();
    memset(g.err_row, 0, sizeof g.err_row);
    g.midi_out.acc = 0;
    for (int i = 0; i < SLOTS; i++) {
        if (g.in_t[i] && !g.in_s[i].fly && x4d_xfer_submit(g.in_t[i]) == 0) g.in_s[i].fly = 1, atomic_fetch_add(&g.pending, 1);
        if (g.out_t[i] && !g.out_s[i].fly) {
            fill_out(g.out_t[i], now);
            if (x4d_xfer_submit(g.out_t[i]) == 0) g.out_s[i].fly = 1, atomic_fetch_add(&g.pending, 1);
        }
    }
    for (int i = 0; i < MIDI_SLOTS; i++)
        if (g.midi_t[i] && !g.midi_s[i].fly && x4d_xfer_submit(g.midi_t[i]) == 0) g.midi_s[i].fly = 1, atomic_fetch_add(&g.pending, 1);
}

// no new submits; 1 when nothing is in flight any more
static int settle(void) {
    atomic_store(&g.stopping, 1);
    for (int i = 0; i < 100 && atomic_load(&g.pending) > 0; i++) {
        x4d_usb_abort(g.usb);
        nap(5);
    }
    return atomic_load(&g.pending) == 0;
}

// ---- start ------------------------------------------------------------------------------------------------------

static int control(uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len) {
    uint64_t t0 = mach_absolute_time();
    int rc = x4d_usb_control(g.usb, type, req, val, idx, data, len, TMO);
    say("xone4d: control %02x %02x value %04x index %04x len %d -> %d after %d ms (%02x %02x %02x)", type, req, val, idx, len, rc,
        (int)((double)(mach_absolute_time() - t0) / P.tps * 1000), len > 0 && data ? data[0] : 0, len > 1 && data ? data[1] : 0, len > 2 && data ? data[2] : 0);
    return rc;
}
// min: the fewest bytes that count as an answer (the 4D answers 'V' with 3 bytes, not 15)
static int ctl_min(uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len, int min) {
    int rc = control(type, req, val, idx, data, len);
    return rc < min || rc > len ? -1 : 0;
}
static int ctl_req(uint8_t type, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data, uint16_t len) { return ctl_min(type, req, val, idx, data, len, len); }

static int read_rate(uint32_t* rate) {
    uint8_t b[3] = {0};
    if (ctl_req(0xA2, 0x81, 0x0100, 0, b, 3)) return -1;
    *rate = xone_rate_value(b);
    return 0;
}

// SET_CUR to the capture endpoint, then to the playback endpoint; the mixer must then report the rate
static int write_rate(uint32_t rate) {
    uint8_t b[3];
    uint32_t got = 0;
    for (int i = 0; i < 2; i++) {
        xone_rate_bytes(rate, b);
        if (ctl_req(0x22, 0x01, 0x0100, i ? g.ep.pcm_out.addr : g.ep.pcm_in.addr, b, 3)) return -1;
    }
    if (read_rate(&got)) return -1;
    if (got != rate) {
        say("xone4d: the mixer reports %u Hz, not %u (is a digital input connected and locked?)", (unsigned)got, (unsigned)rate);
        return -1;
    }
    return 0;
}

static int confirm_and_clear(void) {
    uint8_t st = 0;
    nap(50);
    if (ctl_req(0xC0, 'I', 0, 0, &st, 1)) return -1;
    if (ctl_req(0x40, 'I', xone_confirm_wvalue(st), 0, NULL, 0)) return -1;
    g.st.status = st;
    nap(500);
    // without this the 4D does not start its audio engine (Ozzy issue 75)
    int r1 = x4d_usb_clear_halt(g.usb, g.ep.pcm_in.addr), r2 = x4d_usb_clear_halt(g.usb, g.ep.pcm_out.addr);
    say("xone4d: clear halt in %d, out %d", r1, r2);
    return r1 || r2 ? -1 : 0;
}

// Both interfaces are on alternate setting 1 when this runs.
static int handshake(uint32_t rate) {
    uint8_t v[15] = {0}, st = 0;
    uint32_t cur = 0;
    int ok = 0;
    for (int i = 0; i < 10 && !ok; i++) {
        ok = !ctl_min(0xC0, 'V', 0, 0, v, 15, 3);
        if (!ok) nap(20);
    }
    if (!ok) return -1;
    memcpy(g.st.firmware, v, 3);
    say("xone4d: chip 0x%02x, audio firmware 1.%d.%d", v[0], v[2] / 10, v[2] % 10);
    if (ctl_req(0xC0, 'I', 0, 0, &st, 1)) return -1;
    say("xone4d: status 0x%02x: clock %s, digital lock %d", st, st & 0x02 ? "automatic" : "internal", (st & 0x05) == 0x04);
    if (read_rate(&cur)) return -1;
    if (!(st & 0x02)) {                                   // clock source "automatic"
        if (ctl_req(0x40, 'I', (uint16_t)(int16_t)(int8_t)(st | 0x02), 0, NULL, 0)) return -1;
        nap(40);
    }
    if (write_rate(rate)) return -1;
    return confirm_and_clear();
}


static void free_all(void) {
    for (int i = 0; i < SLOTS; i++) {
        x4d_xfer_free(g.out_t[i]), x4d_xfer_free(g.in_t[i]);
        g.out_t[i] = g.in_t[i] = NULL;
    }
    for (int i = 0; i < MIDI_SLOTS; i++) x4d_xfer_free(g.midi_t[i]), g.midi_t[i] = NULL;
}

// alternate setting 1 on both interfaces, handshake at `rate`, buffers, requests
static int streams_open(uint32_t rate) {
    // SET_INTERFACE was seen to stall once right after the requests had been taken back from a streaming mixer
    int sel = -1;
    for (int i = 0; i < 3 && sel && !atomic_load(&g.lost); i++) {
        if (i) nap(100);
        sel = x4d_usb_select(g.usb, &g.ep);
    }
    if (sel) return X4D_BAD_DESC;
    if (g.ep.pcm_out.mps > 512 && g.ep.pcm_out.mps != 964) say("xone4d: unexpected playback packet size %u", g.ep.pcm_out.mps);
    if (handshake(rate)) return X4D_HANDSHAKE;
    g.rate = rate;
    for (int i = 0; i < g.tun.out_transfers; i++) {
        g.out_s[i] = (Slot){0, 0};
        if (!(g.out_t[i] = x4d_xfer_new(g.usb, g.ep.pcm_out.addr, (uint32_t)(g.subs * xone_sub_size(g.ep.pcm_out.mps)), out_done, &g.out_s[i]))) return X4D_NO_MEMORY;
    }
    for (int i = 0; i < g.tun.in_transfers; i++) {
        g.in_s[i] = (Slot){1, 0};
        if (!(g.in_t[i] = x4d_xfer_new(g.usb, g.ep.pcm_in.addr, (uint32_t)g.tun.in_bytes, in_done, &g.in_s[i]))) return X4D_NO_MEMORY;
    }
    for (int i = 0; i < MIDI_SLOTS; i++) {
        g.midi_s[i] = (Slot){2, 0};
        if (!(g.midi_t[i] = x4d_xfer_new(g.usb, g.ep.midi_in.addr, g.ep.midi_in.mps <= 512 ? g.ep.midi_in.mps : 512, midi_done, &g.midi_s[i]))) return X4D_NO_MEMORY;
    }
    uint64_t before = atomic_load(&g.in_abs);
    atomic_store(&g.stopping, 0);
    x4d_usb_sync(g.usb, start_all, NULL);
    // streaming counts as started when capture frames arrive
    for (int i = 0; i < 100 && atomic_load(&g.in_abs) == before && !atomic_load(&g.lost); i++) nap(5);
    if (atomic_load(&g.in_abs) == before || atomic_load(&g.lost)) {
        say("xone4d: no capture data after the handshake");
        return X4D_NO_STREAM;
    }
    return X4D_OK;
}

static void streams_close(void) {
    if (settle()) free_all();
    else {                                                // never seen; the buffers are leaked rather than freed in flight
        say("xone4d: %d request(s) did not come back", atomic_load(&g.pending));
        memset(g.out_t, 0, sizeof g.out_t), memset(g.in_t, 0, sizeof g.in_t), memset(g.midi_t, 0, sizeof g.midi_t);
        atomic_store(&g.pending, 0);
    }
}

static int fail(int rc) {
    if (g.usb) {
        streams_close();
        x4d_usb_close(g.usb);
    }
    g.usb = NULL;
    return rc;
}

static int start_locked(uint32_t rate, const X4dConfig* cfg, X4dLog log, void (*lost)(void)) {
    if (atomic_load(&g.running)) return X4D_OK;
    if (rate != 44100 && rate != 48000) return X4D_BAD_RATE;
    memset(&g, 0, sizeof g);
    g.log = log;
    g.lost_cb = lost;
    g.rate = rate;
    if (P.tps == 0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        P.tps = 1e9 * tb.denom / tb.numer;
    }
    g.epoch = mach_absolute_time();

    int rc = x4d_usb_open(&g.usb, cfg ? cfg->backend : X4D_BACKEND_AUTO, log, on_gone, NULL);
    if (rc) return rc == X4D_USB_NOT_FOUND ? X4D_NOT_FOUND : rc == X4D_USB_BUSY ? X4D_BUSY : X4D_NO_OPEN;
    x4d_default_tuning(&g.tun, x4d_usb_realtime(g.usb));
    if (cfg) {
        const X4dTuning* t = &cfg->tuning;
        if (t->out_transfers >= 2 && t->out_transfers <= SLOTS) g.tun.out_transfers = t->out_transfers;
        if (t->out_frames >= 20 && t->out_frames <= 200 && t->out_frames % 20 == 0) g.tun.out_frames = t->out_frames;
        if (t->in_transfers >= 2 && t->in_transfers <= SLOTS) g.tun.in_transfers = t->in_transfers;
        if (t->in_bytes >= 1024 && t->in_bytes <= IN_BYTES && t->in_bytes % 1024 == 0) g.tun.in_bytes = t->in_bytes;
    }
    g.subs = g.tun.out_frames / XONE_SUB_FRAMES;
    if ((rc = streams_open(rate))) return fail(rc);
    say("xone4d: streaming at %u Hz over %s%s: playback %d x %d frames, capture %d x %d frames in flight", (unsigned)rate, x4d_usb_backend(g.usb),
        x4d_usb_realtime(g.usb) ? " (real-time thread)" : " (NOT real-time)", g.tun.out_transfers, g.tun.out_frames, g.tun.in_transfers, g.tun.in_bytes / XONE_IN_FRAME);
    g.st.realtime = x4d_usb_realtime(g.usb);
    atomic_store(&g.running, 1);
    return X4D_OK;
}

int x4d_start(uint32_t rate, const X4dConfig* cfg, X4dLog log, void (*lost)(void)) {
    pthread_mutex_lock(&ctl);
    int rc = start_locked(rate, cfg, log, lost);
    pthread_mutex_unlock(&ctl);
    return rc;
}

void x4d_stop(void) {
    pthread_mutex_lock(&ctl);
    if (g.usb) {
        atomic_store(&g.running, 0);
        atomic_store(&g.io_on, 0);
        streams_close();
        x4d_usb_close(g.usb);
        g.usb = NULL;
        say("xone4d: stopped");
    }
    pthread_mutex_unlock(&ctl);
}

int x4d_running(void) { return atomic_load(&g.running) && !atomic_load(&g.lost); }
uint32_t x4d_rate(void) { return g.rate; }

// Stops the requests and goes through the whole start sequence again (alternate setting, handshake), without a
// reset. A SET_CUR right after streaming, without this, was not answered (timeout, measured).
static int restream_locked(uint32_t rate) {
    uint32_t old = g.rate;
    streams_close();
    int rc = streams_open(rate);
    if (rc && rate != old) {                              // back to the rate that worked
        streams_close();
        if (streams_open(old)) set_lost("no stream after a failed rate change", rc);
    }
    return rc;
}

int x4d_set_rate(uint32_t rate) {
    if (rate != 44100 && rate != 48000) return X4D_BAD_RATE;
    pthread_mutex_lock(&ctl);
    int rc = X4D_NO_STREAM;
    if (g.usb && atomic_load(&g.running) && !atomic_load(&g.lost)) {
        rc = restream_locked(rate);
        say("xone4d: rate change to %u: %s", (unsigned)rate, rc ? "failed" : "ok");
    }
    pthread_mutex_unlock(&ctl);
    return rc;
}

static void recover_async(void* c) {
    (void)c;
    pthread_mutex_lock(&ctl);
    if (g.usb && atomic_load(&g.running) && !atomic_load(&g.lost)) {
        g.st.recoveries++;
        int rc = restream_locked(g.rate);
        say("xone4d: the stream had stopped; restarted: %s", rc ? "failed" : "ok");
        if (rc) {
            streams_close();                              // nothing half open; x4d_health asks for the next try
            if (++g.recover_fails >= 3) set_lost("no stream after three restarts", rc);
        } else g.recover_fails = 0;
        g.health_last = 0;
    }
    atomic_store(&g.recovering, 0);
    pthread_mutex_unlock(&ctl);
}

// The watchdog that does not depend on any completion: no capture frame since the previous call means the stream is
// dead (requests taken back during sleep, a mixer that stopped answering). Three failed restarts report the device lost.
void x4d_health(void) {
    if (!g.usb || !atomic_load(&g.running) || atomic_load(&g.lost) || atomic_load(&g.recovering)) return;
    uint64_t f = atomic_load(&g.in_abs);
    if (f == g.health_last) kick_recover();
    // far fewer frames than the rate allows, but not none: the process is being scheduled too rarely (background
    // priority while no client does I/O); the mixer then drops capture data. Said once per change.
    int slow = g.health_last && f != g.health_last && (double)(f - g.health_last) < 0.5 * 2.0 * g.rate;
    if (slow != g.slow_said) {
        g.slow_said = slow;
        say(slow ? "xone4d: only %u capture frames in the last 2 s: the USB thread is scheduled too rarely (process throttled?)"
                 : "xone4d: capture is delivering the full rate again", (unsigned)(f - g.health_last));
    }
    g.health_last = f;
}

void x4d_debug_abort(void) {
    pthread_mutex_lock(&ctl);
    if (g.usb) x4d_usb_abort(g.usb);
    pthread_mutex_unlock(&ctl);
}

void x4d_stats_peek(X4dStats* s) {
    *s = g.st;
    s->running = atomic_load(&g.running);
    s->lost = atomic_load(&g.lost);
    s->rate = g.rate;
    Clock c = clock_get();
    s->measured_rate = c.valid && c.tpf > 0 ? P.tps / c.tpf : 0;
}

void x4d_stats(X4dStats* s) {
    *s = g.st;
    s->running = atomic_load(&g.running);
    s->lost = atomic_load(&g.lost);
    s->rate = g.rate;
    Clock c = clock_get();
    s->measured_rate = c.valid ? P.tps / c.tpf : 0;
    g.st.max_in_gap_ms = 0;
    memset(g.st.in_peak, 0, sizeof g.st.in_peak);
    memset(g.st.out_peak, 0, sizeof g.st.out_peak);
}

// ---- client side ------------------------------------------------------------------------------------------------

void x4d_io_begin(void) {
    Clock c = clock_get();
    int64_t base = c.valid ? (int64_t)clock_frames(&c, mach_absolute_time()) : (int64_t)atomic_load(&g.in_abs);
    atomic_store(&g.base, base);
    atomic_store(&g.out_wend, (uint64_t)base);
    g.zts_valid = 0;
    atomic_store_explicit(&g.io_on, 1, memory_order_release);
}

void x4d_io_end(void) { atomic_store_explicit(&g.io_on, 0, memory_order_release); }

void x4d_zero_timestamp(double* sample_time, uint64_t* host_time) {
    Clock c = clock_get();
    uint64_t now = mach_absolute_time();
    int64_t base = atomic_load_explicit(&g.base, memory_order_relaxed);
    if (!c.valid) {                                       // no stream (device gone): free-running nominal clock
        if (!g.zts_valid) g.zts_valid = 1, g.zts_n = 0, g.zts_host = now;
        double per = X4D_ZTS_PERIOD * P.tps / (g.rate ? g.rate : 48000);
        if (per < 1) per = 1e15;                          // never started: no time passes
        while ((double)(now - g.zts_host) >= per) g.zts_host += (uint64_t)per, g.zts_n++;
    } else {
        int64_t n = (int64_t)floor((clock_frames(&c, now) - (double)base) / X4D_ZTS_PERIOD);
        if (n < 0) n = 0;
        if (!g.zts_valid || n > g.zts_n) {
            uint64_t h = g.epoch + (uint64_t)(int64_t)clock_time(&c, (double)(base + n * X4D_ZTS_PERIOD));
            if (g.zts_valid && h <= g.zts_host) h = g.zts_host + 1;
            g.zts_n = n;
            g.zts_host = h;
            g.zts_valid = 1;
        }
    }
    *sample_time = (double)(g.zts_n * X4D_ZTS_PERIOD);
    *host_time = g.zts_host;
}

void x4d_write(int64_t sample_time, const float* in, uint32_t frames) {
    uint64_t abs = (uint64_t)(atomic_load_explicit(&g.base, memory_order_relaxed) + sample_time);
    uint64_t wend = atomic_load_explicit(&g.out_wend, memory_order_relaxed);
    if (abs > wend && abs - wend < X4D_RING)              // the client skipped a stretch: it must not play old audio
        for (uint64_t f = wend; f < abs; f++) memset(out_ring[f & MASK], 0, sizeof out_ring[0]);
    for (uint32_t i = 0; i < frames; i++) memcpy(out_ring[(abs + i) & MASK], in + (size_t)i * X4D_CH, sizeof out_ring[0]);
    if (abs + frames > wend || wend - (abs + frames) > X4D_RING) atomic_store_explicit(&g.out_wend, abs + frames, memory_order_release);
}

void x4d_read(int64_t sample_time, float* out, uint32_t frames) {
    uint64_t abs = (uint64_t)(atomic_load_explicit(&g.base, memory_order_relaxed) + sample_time);
    uint64_t have = atomic_load_explicit(&g.in_abs, memory_order_acquire);
    for (uint32_t i = 0; i < frames; i++) {
        uint64_t f = abs + i;
        if (f < have && f + X4D_RING > have) memcpy(out + (size_t)i * X4D_CH, in_ring[f & MASK], sizeof in_ring[0]);
        else {
            memset(out + (size_t)i * X4D_CH, 0, sizeof in_ring[0]);
            g.st.in_gap++;
        }
    }
}

int x4d_out_latency(void) { return g.tun.out_transfers * g.tun.out_frames; }
int x4d_in_latency(void) { return g.tun.in_bytes / XONE_IN_FRAME; }
// How far the client has to stay away from "now": the jitter of our own timing. With the real-time thread about
// 1 ms (the mixer hands data over in bursts of about a millisecond); with completions on a dispatch queue 10 ms.
int x4d_out_safety(void) { return g.st.realtime || !g.usb ? 96 : 480; }
int x4d_in_safety(void) { return g.tun.in_bytes / XONE_IN_FRAME + (g.st.realtime || !g.usb ? 80 : 480); }

// ---- MIDI -------------------------------------------------------------------------------------------------------

int x4d_midi_send(const uint8_t* b, int n) { return x4d_running() ? xone_out_put(&g.midi_out, b, n) : 0; }

int x4d_midi_recv(X4dMidiEvent* ev, int max) {
    int n = 0;
    uint32_t r = atomic_load_explicit(&P.mi_r, memory_order_relaxed);
    while (n < max && r != atomic_load_explicit(&P.mi_w, memory_order_acquire)) ev[n++] = P.midi_in[r++ % MIDI_Q];
    atomic_store_explicit(&P.mi_r, r, memory_order_release);
    return n;
}

void x4d_midi_notify(void (*fn)(void)) { P.midi_notify = fn; }
