// Derived from Ozzy (MIT, (c) 2024 Marcel Bierling), see ../LICENSE. Written as loops instead of the unrolled code.
#include "xone4d_proto.h"

#include <stdio.h>
#include <string.h>

void xone_encode_frame(uint8_t out[XONE_OUT_FRAME], const int32_t* s, int nch) {
    memset(out, 0, XONE_OUT_FRAME);
    for (int c = 0; c < nch && c < XONE_MAX_CH; c++) {
        uint8_t* half = out + (c & 1 ? 24 : 0);      // channels 1,3,5.. / 2,4,6..
        int lane = c >> 1;
        uint32_t v = (uint32_t)s[c] & 0xFFFFFFu;
        for (int i = 0; i < 24; i++) half[i] |= (uint8_t)(((v >> (23 - i)) & 1u) << lane);    // MSB first
    }
}

void xone_decode_frame(int32_t* s, const uint8_t in[XONE_IN_FRAME], int nch) {
    for (int c = 0; c < nch && c < XONE_MAX_CH; c++) {
        const uint8_t* half = in + (c & 1 ? 32 : 0);
        int lane = c >> 1;
        uint32_t v = 0;
        for (int i = 0; i < 24; i++) v = v << 1 | ((half[i] >> lane) & 1u);
        s[c] = (int32_t)(v << 8) >> 8;
    }
}

int xone_sub_size(int mps) { return mps <= 512 ? 512 : 482; }

int xone_frame_offset(int mps, int frame) {
    int sub = frame / XONE_SUB_FRAMES, i = frame % XONE_SUB_FRAMES;
    // 482: nine frames, MIDI, control, the tenth frame
    return sub * xone_sub_size(mps) + i * XONE_OUT_FRAME + (mps > 512 && i == XONE_SUB_FRAMES - 1 ? 2 : 0);
}

int xone_midi_offset(int mps, int sub) {
    return sub * xone_sub_size(mps) + (mps <= 512 ? XONE_SUB_FRAMES : XONE_SUB_FRAMES - 1) * XONE_OUT_FRAME;
}

void xone_out_init(uint8_t* buf, int mps, int subs) {
    memset(buf, 0, (size_t)subs * (size_t)xone_sub_size(mps));
    for (int k = 0; k < subs; k++) {
        int m = xone_midi_offset(mps, k);
        buf[m] = XONE_MIDI_IDLE;
        buf[m + 1] = XONE_MIDI_CTL_IDLE;
    }
}

void xone_rate_bytes(uint32_t rate, uint8_t b[3]) {
    b[0] = rate & 0xFF;
    b[1] = (rate >> 8) & 0xFF;
    b[2] = (rate >> 16) & 0xFF;
}

uint32_t xone_rate_value(const uint8_t b[3]) { return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16; }

uint16_t xone_confirm_wvalue(uint8_t status) { return (uint16_t)(int16_t)(int8_t)(status | 0x30); }

int xone_parse_config(const uint8_t* d, int len, XoneEps* e, void (*line)(void*, const char*), void* ctx) {
    memset(e, 0, sizeof *e);
    int iface = -1, alt = -1;
    char l[160];
    for (int p = 0; p + 2 <= len;) {
        int n = d[p], t = d[p + 1];
        if (n < 2 || p + n > len) {
            if (line) line(ctx, "descriptor: cut short or malformed");
            return -1;
        }
        l[0] = 0;
        if (t == 2 && n >= 9) {
            e->n_if = d[p + 4];
            snprintf(l, sizeof l, "config: total %d, interfaces %d, value %d, attributes 0x%02x", d[p + 2] | d[p + 3] << 8, d[p + 4], d[p + 5], d[p + 7]);
        } else if (t == 4 && n >= 9) {
            iface = d[p + 2];
            alt = d[p + 3];
            snprintf(l, sizeof l, " interface %d alt %d: class %02x/%02x/%02x, %d endpoint(s)", iface, alt, d[p + 5], d[p + 6], d[p + 7], d[p + 4]);
        } else if (t == 5 && n >= 7) {
            XoneEp ep = {d[p + 2], (uint8_t)(d[p + 3] & 3), (uint16_t)(d[p + 4] | d[p + 5] << 8)};
            static const char* const TN[] = {"control", "isochronous", "bulk", "interrupt"};
            snprintf(l, sizeof l, "  endpoint 0x%02x %s, wMaxPacketSize %u, bInterval %d", ep.addr, TN[ep.type], ep.mps, d[p + 6]);
            if (alt == 1 && ep.type >= 2) {
                if (iface == 0 && !(ep.addr & 0x80)) e->pcm_out = ep;
                if (iface == 0 && (ep.addr & 0x80)) e->midi_in = ep;
                if (iface == 1 && (ep.addr & 0x80)) e->pcm_in = ep;
            }
        } else snprintf(l, sizeof l, " descriptor type 0x%02x, %d bytes", t, n);
        if (line) line(ctx, l);
        p += n;
    }
    return e->pcm_out.addr && e->pcm_in.addr && e->midi_in.addr ? 0 : -2;
}
