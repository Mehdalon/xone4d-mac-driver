// Framing derived from Ozzy (MIT, (c) 2024 Marcel Bierling), see ../LICENSE.
#include "xone4d_midi.h"

#include "xone4d_proto.h"

int xone_midi_byte(XoneParser* p, uint8_t b, XoneMsg* out) {
    if (b >= 0xF8) {                                  // real time: may stand inside another message
        if (b == XONE_MIDI_IDLE) return 0;
        *out = (XoneMsg){b, 0, 0};
        return 1;
    }
    if (b & 0x80) {
        p->sysex = b == 0xF0;
        p->have = 0;
        p->status = b < 0xF0 ? b : 0;                 // system common ends running status; the 4D sends none
        return 0;
    }
    if (p->sysex || !p->status) return 0;
    p->d[p->have++] = b;
    int need = (p->status & 0xE0) == 0xC0 ? 1 : 2;
    if (p->have < need) return 0;
    p->have = 0;                                      // running status stays
    *out = (XoneMsg){p->status, p->d[0], (uint8_t)(need == 2 ? p->d[1] : 0)};
    return 1;
}

int xone_midi_frame(const uint8_t* f, int len, uint8_t out[4]) {
    int n = 0;
    for (int i = 0; i < len && i < 4; i++)
        if (f[i] != XONE_MIDI_IDLE) out[n++] = f[i];
    return n;
}

void xone_ring_put(XoneMsgRing* q, XoneMsg m) {
    uint32_t w = q->w;
    if (w - __atomic_load_n(&q->r, __ATOMIC_ACQUIRE) >= XONE_RING) {
        q->dropped++;
        return;
    }
    q->m[w % XONE_RING] = m;
    __atomic_store_n(&q->w, w + 1, __ATOMIC_RELEASE);
}

int xone_ring_get(XoneMsgRing* q, XoneMsg* m) {
    uint32_t r = q->r;
    if (r == __atomic_load_n(&q->w, __ATOMIC_ACQUIRE)) return 0;
    *m = q->m[r % XONE_RING];
    __atomic_store_n(&q->r, r + 1, __ATOMIC_RELEASE);
    return 1;
}

int xone_out_put(XoneOut* o, const uint8_t* b, int n) {
    uint32_t w = o->w;
    if (n < 0 || w - __atomic_load_n(&o->r, __ATOMIC_ACQUIRE) + (uint32_t)n > XONE_RING) return 0;
    for (int i = 0; i < n; i++) o->b[(w + (uint32_t)i) % XONE_RING] = b[i];
    __atomic_store_n(&o->w, w + (uint32_t)n, __ATOMIC_RELEASE);
    return 1;
}

uint8_t xone_out_slot(XoneOut* o, uint32_t rate) {
    o->acc += 2500 * XONE_SUB_FRAMES;                 // 2500 byte/s at the stream's sample rate
    if (o->acc < rate) return XONE_MIDI_IDLE;         // this slot is closed
    o->acc -= rate;
    uint32_t r = o->r;
    if (r == __atomic_load_n(&o->w, __ATOMIC_ACQUIRE)) return XONE_MIDI_IDLE;
    uint8_t b = o->b[r % XONE_RING];
    __atomic_store_n(&o->r, r + 1, __ATOMIC_RELEASE);
    return b;
}
