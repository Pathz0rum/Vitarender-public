#include "vren_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <psp2/io/fcntl.h>

/*
 * VitaRender Clean-Room Baseline JFIF JPEG Encoder (4:2:0 YCbCr).
 *
 * Implements standard ITU-T T.81 / JFIF baseline DCT encoding from scratch
 * (Annex K luminance/chrominance quantization & Huffman tables, separable
 * AAN 8x8 2D DCT, 4:2:0 subsampling, 8 KiB buffered I/O).
 *
 * Zero external dependencies. Released into the public domain (The Unlicense).
 */

/* Standard ITU-T T.81 Zig-Zag scan order */
static const uint8_t k_zigzag[64] = {
     0,  1,  5,  6, 14, 15, 27, 28,
     2,  4,  7, 13, 16, 26, 29, 42,
     3,  8, 12, 17, 25, 30, 41, 43,
     9, 11, 18, 24, 31, 40, 44, 53,
    10, 19, 23, 32, 39, 45, 52, 54,
    20, 22, 33, 38, 46, 51, 55, 60,
    21, 34, 37, 47, 50, 56, 59, 61,
    35, 36, 48, 49, 57, 58, 62, 63
};

/* Standard ITU-T T.81 Annex K.1 Luminance Quantization Table (natural order) */
static const uint8_t k_std_q_y[64] = {
    16, 11, 10, 16, 24,  40,  51,  61,
    12, 12, 14, 19, 26,  58,  60,  55,
    14, 13, 16, 24, 40,  57,  69,  56,
    14, 17, 22, 29, 51,  87,  80,  62,
    18, 22, 37, 56, 68, 109, 103,  77,
    24, 35, 55, 64, 81, 104, 113,  92,
    49, 64, 78, 87,103, 121, 120, 101,
    72, 92, 95, 98,112, 100, 103,  99
};

/* Standard ITU-T T.81 Annex K.1 Chrominance Quantization Table (natural order) */
static const uint8_t k_std_q_c[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99
};

/* Standard ITU-T T.81 Annex K.3 Huffman tables */
static const uint8_t k_dc_y_bits[16] = { 0,1,5,1,1,1,1,1,1,0,0,0,0,0,0,0 };
static const uint8_t k_dc_y_vals[12] = { 0,1,2,3,4,5,6,7,8,9,10,11 };

static const uint8_t k_dc_c_bits[16] = { 0,3,1,1,1,1,1,1,1,1,1,0,0,0,0,0 };
static const uint8_t k_dc_c_vals[12] = { 0,1,2,3,4,5,6,7,8,9,10,11 };

static const uint8_t k_ac_y_bits[16] = { 0,2,1,3,3,2,4,3,5,5,4,4,0,0,1,125 };
static const uint8_t k_ac_y_vals[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xA1,0x08,0x23,0x42,0xB1,0xC1,0x15,0x52,0xD1,0xF0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0A,0x16,0x17,0x18,0x19,0x1A,0x25,0x26,0x27,0x28,
    0x29,0x2A,0x34,0x35,0x36,0x37,0x38,0x39,0x3A,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4A,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5A,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6A,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7A,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8A,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9A,0xA2,0xA3,0xA4,0xA5,0xA6,0xA7,
    0xA8,0xA9,0xAA,0xB2,0xB3,0xB4,0xB5,0xB6,0xB7,0xB8,0xB9,0xBA,0xC2,0xC3,0xC4,0xC5,
    0xC6,0xC7,0xC8,0xC9,0xCA,0xD2,0xD3,0xD4,0xD5,0xD6,0xD7,0xD8,0xD9,0xDA,0xE1,0xE2,
    0xE3,0xE4,0xE5,0xE6,0xE7,0xE8,0xE9,0xEA,0xF1,0xF2,0xF3,0xF4,0xF5,0xF6,0xF7,0xF8,
    0xF9,0xFA
};

static const uint8_t k_ac_c_bits[16] = { 0,2,1,2,4,4,3,4,7,5,4,4,0,1,2,119 };
static const uint8_t k_ac_c_vals[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xA1,0xB1,0xC1,0x09,0x23,0x33,0x52,0xF0,
    0x15,0x62,0x72,0xD1,0x0A,0x16,0x24,0x34,0xE1,0x25,0xF1,0x17,0x18,0x19,0x1A,0x26,
    0x27,0x28,0x29,0x2A,0x35,0x36,0x37,0x38,0x39,0x3A,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4A,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5A,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6A,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7A,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8A,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9A,0xA2,0xA3,0xA4,0xA5,
    0xA6,0xA7,0xA8,0xA9,0xAA,0xB2,0xB3,0xB4,0xB5,0xB6,0xB7,0xB8,0xB9,0xBA,0xC2,0xC3,
    0xC4,0xC5,0xC6,0xC7,0xC8,0xC9,0xCA,0xD2,0xD3,0xD4,0xD5,0xD6,0xD7,0xD8,0xD9,0xDA,
    0xE2,0xE3,0xE4,0xE5,0xE6,0xE7,0xE8,0xE9,0xEA,0xF2,0xF3,0xF4,0xF5,0xF6,0xF7,0xF8,
    0xF9,0xFA
};

typedef struct {
    uint16_t code[256];
    uint8_t  len[256];
} JpgHuff;

typedef struct {
    SceUID   fd;
    uint8_t  buf[8192];
    uint32_t pos;
    uint32_t bitbuf;
    int      bitcnt;
    bool     err;
} JpgWriter;

static void jpgFlush(JpgWriter *w) {
    if (w->pos > 0u && !w->err) {
        if (sceIoWrite(w->fd, w->buf, w->pos) != (int)w->pos) w->err = true;
    }
    w->pos = 0u;
}

static inline void jpgPutByte(JpgWriter *w, uint8_t b) {
    if (w->pos >= sizeof(w->buf)) jpgFlush(w);
    if (w->pos < sizeof(w->buf)) w->buf[w->pos++] = b;
}

static void jpgPutBytes(JpgWriter *w, const uint8_t *p, uint32_t n) {
    while (n > 0u) {
        uint32_t avail = (uint32_t)sizeof(w->buf) - w->pos;
        if (avail == 0u) {
            jpgFlush(w);
            avail = (uint32_t)sizeof(w->buf);
        }
        uint32_t take = (n < avail) ? n : avail;
        memcpy(w->buf + w->pos, p, take);
        w->pos += take;
        p      += take;
        n      -= take;
    }
}

static inline void jpgPutBits(JpgWriter *w, uint32_t bits, int nbits) {
    w->bitbuf = (w->bitbuf << nbits) | (bits & ((1u << nbits) - 1u));
    w->bitcnt += nbits;
    while (w->bitcnt >= 8) {
        w->bitcnt -= 8;
        uint8_t b = (uint8_t)((w->bitbuf >> w->bitcnt) & 0xFFu);
        jpgPutByte(w, b);
        if (b == 0xFFu) jpgPutByte(w, 0x00u);
    }
}

static void jpgPadBits(JpgWriter *w) {
    if (w->bitcnt > 0) {
        jpgPutBits(w, 0x7Fu, 8 - w->bitcnt);
    }
}

static void jpgBuildHuff(JpgHuff *h, const uint8_t bits[16], const uint8_t *vals) {
    memset(h, 0, sizeof(*h));
    uint32_t code = 0;
    int idx = 0;
    for (int len = 1; len <= 16; ++len) {
        for (int i = 0; i < bits[len - 1]; ++i) {
            uint8_t sym = vals[idx++];
            h->code[sym] = (uint16_t)code;
            h->len[sym]  = (uint8_t)len;
            code++;
        }
        code <<= 1;
    }
}

/* Fast AAN (Arai-Agui-Nakajima) separable 8x8 2D DCT */
static void jpgDct8x8(float d[64]) {
    const float c4 = 0.707106781f;
    const float c2 = 0.541196100f;
    const float c6 = 1.306562965f;
    const float c3 = 0.382683433f;

    /* Pass 1: rows */
    for (int r = 0; r < 8; ++r) {
        float *p = d + r * 8;
        float t0 = p[0] + p[7], t7 = p[0] - p[7];
        float t1 = p[1] + p[6], t6 = p[1] - p[6];
        float t2 = p[2] + p[5], t5 = p[2] - p[5];
        float t3 = p[3] + p[4], t4 = p[3] - p[4];

        float t10 = t0 + t3, t13 = t0 - t3;
        float t11 = t1 + t2, t12 = t1 - t2;

        p[0] = t10 + t11;
        p[4] = t10 - t11;

        float z1 = (t12 + t13) * c4;
        p[2] = t13 + z1;
        p[6] = t13 - z1;

        float a0 = t4 + t5;
        float a1 = t5 + t6;
        float a2 = t6 + t7;
        float z5 = (a0 - a2) * c3;
        float z2 = c2 * a0 + z5;
        float z4 = c6 * a2 + z5;
        float z3 = a1 * c4;
        float z11 = t7 + z3;
        float z13 = t7 - z3;

        p[5] = z13 + z2;
        p[3] = z13 - z2;
        p[1] = z11 + z4;
        p[7] = z11 - z4;
    }

    /* Pass 2: columns */
    for (int c = 0; c < 8; ++c) {
        float *p = d + c;
        float t0 = p[0]  + p[56], t7 = p[0]  - p[56];
        float t1 = p[8]  + p[48], t6 = p[8]  - p[48];
        float t2 = p[16] + p[40], t5 = p[16] - p[40];
        float t3 = p[24] + p[32], t4 = p[24] - p[32];

        float t10 = t0 + t3, t13 = t0 - t3;
        float t11 = t1 + t2, t12 = t1 - t2;

        p[0]  = t10 + t11;
        p[32] = t10 - t11;

        float z1 = (t12 + t13) * c4;
        p[16] = t13 + z1;
        p[48] = t13 - z1;

        float a0 = t4 + t5;
        float a1 = t5 + t6;
        float a2 = t6 + t7;
        float z5 = (a0 - a2) * c3;
        float z2 = c2 * a0 + z5;
        float z4 = c6 * a2 + z5;
        float z3 = a1 * c4;
        float z11 = t7 + z3;
        float z13 = t7 - z3;

        p[40] = z13 + z2;
        p[24] = z13 - z2;
        p[8]  = z11 + z4;
        p[56] = z11 - z4;
    }
}

static inline int jpgBitCategory(int v) {
    int av = (v < 0) ? -v : v;
    int c = 0;
    while (av > 0) { av >>= 1; c++; }
    return c;
}

static int jpgEncodeBlock(JpgWriter *w, float block[64], const float inv_q[64],
                          const JpgHuff *h_dc, const JpgHuff *h_ac, int prev_dc)
{
    jpgDct8x8(block);

    int zz[64];
    for (int i = 0; i < 64; ++i) {
        float v = block[i] * inv_q[i];
        zz[k_zigzag[i]] = (int)(v >= 0.0f ? (v + 0.5f) : (v - 0.5f));
    }

    int dc   = zz[0];
    int diff = dc - prev_dc;
    int cat  = jpgBitCategory(diff);
    jpgPutBits(w, h_dc->code[cat], h_dc->len[cat]);
    if (cat > 0) {
        uint32_t bits = (diff < 0) ? (uint32_t)(diff + ((1 << cat) - 1)) : (uint32_t)diff;
        jpgPutBits(w, bits, cat);
    }

    int last_nz = 63;
    while (last_nz > 0 && zz[last_nz] == 0) last_nz--;

    int zero_run = 0;
    for (int i = 1; i <= last_nz; ++i) {
        int v = zz[i];
        if (v == 0) {
            zero_run++;
            if (zero_run == 16) {
                jpgPutBits(w, h_ac->code[0xF0], h_ac->len[0xF0]); /* ZRL */
                zero_run = 0;
            }
        } else {
            int ac_cat = jpgBitCategory(v);
            uint8_t sym = (uint8_t)((zero_run << 4) | ac_cat);
            jpgPutBits(w, h_ac->code[sym], h_ac->len[sym]);
            uint32_t bits = (v < 0) ? (uint32_t)(v + ((1 << ac_cat) - 1)) : (uint32_t)v;
            jpgPutBits(w, bits, ac_cat);
            zero_run = 0;
        }
    }
    if (last_nz < 63) {
        jpgPutBits(w, h_ac->code[0x00], h_ac->len[0x00]); /* EOB */
    }
    return dc;
}

static void jpgWriteDqt(JpgWriter *w, uint8_t id, const uint8_t q_zz[64]) {
    uint8_t hdr[5] = { 0xFF, 0xDB, 0x00, 0x43, id };
    jpgPutBytes(w, hdr, sizeof(hdr));
    jpgPutBytes(w, q_zz, 64u);
}

static void jpgWriteDht(JpgWriter *w, uint8_t tc_th, const uint8_t bits[16], const uint8_t *vals, uint32_t nvals) {
    uint16_t len = (uint16_t)(19u + nvals);
    uint8_t hdr[5] = { 0xFF, 0xC4, (uint8_t)(len >> 8), (uint8_t)(len & 0xFF), tc_th };
    jpgPutBytes(w, hdr, sizeof(hdr));
    jpgPutBytes(w, bits, 16u);
    jpgPutBytes(w, vals, nvals);
}

bool vrenWriteJpegRgba(const char *path, const uint8_t *rgba,
                       uint32_t width, uint32_t height, uint32_t stride_px, int quality)
{
    if (!path || !rgba || width == 0u || height == 0u) return false;
    if (quality < 10) quality = 10;
    if (quality > 98) quality = 98;

    SceUID fd = sceIoOpen(path, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return false;

    /* Scale standard quantization tables by quality (IJG standard scale formula) */
    int qscale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);
    static const float k_aan[8] = {
        1.0f, 1.387039845f, 1.306562965f, 1.175875602f,
        1.0f, 0.785694958f, 0.541196100f, 0.275899379f
    };

    uint8_t q_y_zz[64], q_c_zz[64];
    float   inv_qy[64], inv_qc[64];
    for (int i = 0; i < 64; ++i) {
        int qy = (k_std_q_y[i] * qscale + 50) / 100;
        int qc = (k_std_q_c[i] * qscale + 50) / 100;
        if (qy < 1) qy = 1; else if (qy > 255) qy = 255;
        if (qc < 1) qc = 1; else if (qc > 255) qc = 255;
        q_y_zz[k_zigzag[i]] = (uint8_t)qy;
        q_c_zz[k_zigzag[i]] = (uint8_t)qc;
        int r = i >> 3, c = i & 7;
        float aan_f = 1.0f / (8.0f * k_aan[r] * k_aan[c]);
        inv_qy[i] = aan_f / (float)qy;
        inv_qc[i] = aan_f / (float)qc;
    }

    JpgHuff h_dc_y, h_dc_c, h_ac_y, h_ac_c;
    jpgBuildHuff(&h_dc_y, k_dc_y_bits, k_dc_y_vals);
    jpgBuildHuff(&h_dc_c, k_dc_c_bits, k_dc_c_vals);
    jpgBuildHuff(&h_ac_y, k_ac_y_bits, k_ac_y_vals);
    jpgBuildHuff(&h_ac_c, k_ac_c_bits, k_ac_c_vals);

    JpgWriter *w = (JpgWriter *)calloc(1, sizeof(JpgWriter));
    if (!w) {
        sceIoClose(fd);
        return false;
    }
    w->fd = fd;

    /* SOI + APP0 (JFIF 1.01) */
    static const uint8_t k_jfif_hdr[] = {
        0xFF, 0xD8,
        0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00,
        0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00
    };
    jpgPutBytes(w, k_jfif_hdr, sizeof(k_jfif_hdr));

    /* DQT (0 = Y, 1 = Cb/Cr) */
    jpgWriteDqt(w, 0x00u, q_y_zz);
    jpgWriteDqt(w, 0x01u, q_c_zz);

    /* SOF0 (Baseline DCT, 8-bit, 3 components, 4:2:0 YCbCr) */
    uint8_t sof0[19] = {
        0xFF, 0xC0, 0x00, 0x11, 0x08,
        (uint8_t)(height >> 8), (uint8_t)(height & 0xFFu),
        (uint8_t)(width  >> 8), (uint8_t)(width  & 0xFFu),
        0x03,
        0x01, 0x22, 0x00, /* Y : 2x2 sampling, Q0 */
        0x02, 0x11, 0x01, /* Cb: 1x1 sampling, Q1 */
        0x03, 0x11, 0x01  /* Cr: 1x1 sampling, Q1 */
    };
    jpgPutBytes(w, sof0, sizeof(sof0));

    /* DHT */
    jpgWriteDht(w, 0x00u, k_dc_y_bits, k_dc_y_vals, sizeof(k_dc_y_vals));
    jpgWriteDht(w, 0x10u, k_ac_y_bits, k_ac_y_vals, sizeof(k_ac_y_vals));
    jpgWriteDht(w, 0x01u, k_dc_c_bits, k_dc_c_vals, sizeof(k_dc_c_vals));
    jpgWriteDht(w, 0x11u, k_ac_c_bits, k_ac_c_vals, sizeof(k_ac_c_vals));

    /* SOS */
    static const uint8_t k_sos[] = {
        0xFF, 0xDA, 0x00, 0x0C, 0x03,
        0x01, 0x00, /* Y  -> DC0 / AC0 */
        0x02, 0x11, /* Cb -> DC1 / AC1 */
        0x03, 0x11, /* Cr -> DC1 / AC1 */
        0x00, 0x3F, 0x00
    };
    jpgPutBytes(w, k_sos, sizeof(k_sos));

    int dc_y = 0, dc_cb = 0, dc_cr = 0;
    float yb[4][64], cb_b[64], cr_b[64];

    for (uint32_t mcu_y = 0; mcu_y < height; mcu_y += 16u) {
        for (uint32_t mcu_x = 0; mcu_x < width; mcu_x += 16u) {
            /* Fill 16x16 MCU -> 4x 8x8 Y blocks + 1x 8x8 Cb + 1x 8x8 Cr */
            for (uint32_t cy = 0; cy < 8u; ++cy) {
                uint32_t y0 = mcu_y + cy * 2u;
                uint32_t y1 = y0 + 1u;
                if (y0 >= height) y0 = height - 1u;
                if (y1 >= height) y1 = height - 1u;
                const uint8_t *row0 = rgba + (size_t)y0 * stride_px * 4u;
                const uint8_t *row1 = rgba + (size_t)y1 * stride_px * 4u;

                for (uint32_t cx = 0; cx < 8u; ++cx) {
                    uint32_t x0 = mcu_x + cx * 2u;
                    uint32_t x1 = x0 + 1u;
                    if (x0 >= width) x0 = width - 1u;
                    if (x1 >= width) x1 = width - 1u;

                    const uint8_t *p00 = row0 + x0 * 4u;
                    const uint8_t *p10 = row0 + x1 * 4u;
                    const uint8_t *p01 = row1 + x0 * 4u;
                    const uint8_t *p11 = row1 + x1 * 4u;

                    /* PS Vita ABGR8888 memory order: [0]=R, [1]=G, [2]=B, [3]=A */
                    float r00 = (float)p00[0], g00 = (float)p00[1], b00 = (float)p00[2];
                    float r10 = (float)p10[0], g10 = (float)p10[1], b10 = (float)p10[2];
                    float r01 = (float)p01[0], g01 = (float)p01[1], b01 = (float)p01[2];
                    float r11 = (float)p11[0], g11 = (float)p11[1], b11 = (float)p11[2];

                    uint32_t q  = ((cy >> 2) << 1) | (cx >> 2); /* 0=TL, 1=TR, 2=BL, 3=BR */
                    uint32_t ly = (cy & 3u) * 2u;
                    uint32_t lx = (cx & 3u) * 2u;
                    float *dst_y = yb[q];

                    dst_y[(ly + 0u) * 8u + (lx + 0u)] = 0.299f * r00 + 0.587f * g00 + 0.114f * b00 - 128.0f;
                    dst_y[(ly + 0u) * 8u + (lx + 1u)] = 0.299f * r10 + 0.587f * g10 + 0.114f * b10 - 128.0f;
                    dst_y[(ly + 1u) * 8u + (lx + 0u)] = 0.299f * r01 + 0.587f * g01 + 0.114f * b01 - 128.0f;
                    dst_y[(ly + 1u) * 8u + (lx + 1u)] = 0.299f * r11 + 0.587f * g11 + 0.114f * b11 - 128.0f;

                    float ra = (r00 + r10 + r01 + r11) * 0.25f;
                    float ga = (g00 + g10 + g01 + g11) * 0.25f;
                    float ba = (b00 + b10 + b01 + b11) * 0.25f;

                    uint32_t cidx = cy * 8u + cx;
                    cb_b[cidx] = -0.168736f * ra - 0.331264f * ga + 0.500000f * ba;
                    cr_b[cidx] =  0.500000f * ra - 0.418688f * ga - 0.081312f * ba;
                }
            }

            dc_y  = jpgEncodeBlock(w, yb[0], inv_qy, &h_dc_y, &h_ac_y, dc_y);
            dc_y  = jpgEncodeBlock(w, yb[1], inv_qy, &h_dc_y, &h_ac_y, dc_y);
            dc_y  = jpgEncodeBlock(w, yb[2], inv_qy, &h_dc_y, &h_ac_y, dc_y);
            dc_y  = jpgEncodeBlock(w, yb[3], inv_qy, &h_dc_y, &h_ac_y, dc_y);
            dc_cb = jpgEncodeBlock(w, cb_b,  inv_qc, &h_dc_c, &h_ac_c, dc_cb);
            dc_cr = jpgEncodeBlock(w, cr_b,  inv_qc, &h_dc_c, &h_ac_c, dc_cr);
        }
    }

    jpgPadBits(w);
    jpgPutByte(w, 0xFFu);
    jpgPutByte(w, 0xD9u); /* EOI */
    jpgFlush(w);

    bool ok = !w->err;
    free(w);
    sceIoClose(fd);
    return ok;
}
