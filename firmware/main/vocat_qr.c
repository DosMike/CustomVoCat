#include "vocat_qr.h"
#include <string.h>

/* Pure-C QR Code Version 2-L (25x25, 34 data codewords, 10 RS EC codewords, max 32 bytes). */

static uint8_t gf_mul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    for (int i = 0; i < 8; ++i) {
        if (b & 1U) r ^= a;
        uint8_t hi = (uint8_t)(a & 0x80U);
        a <<= 1;
        if (hi) a ^= 0x1DU; /* x^8 + x^4 + x^3 + x^2 + 1 */
        b >>= 1;
    }
    return r;
}

static void rs_compute_ec(const uint8_t *data, size_t data_len, uint8_t *ec, size_t ec_len)
{
    uint8_t gen[16] = {0};
    gen[0] = 1;
    uint8_t root = 1;
    for (size_t i = 0; i < ec_len; ++i) {
        for (size_t j = i + 1; j > 0; --j) {
            gen[j] ^= gf_mul(gen[j - 1], root);
        }
        root = gf_mul(root, 2);
    }
    memset(ec, 0, ec_len);
    for (size_t i = 0; i < data_len; ++i) {
        uint8_t factor = (uint8_t)(data[i] ^ ec[0]);
        memmove(ec, ec + 1, ec_len - 1);
        ec[ec_len - 1] = 0;
        for (size_t j = 0; j < ec_len; ++j) {
            ec[j] ^= gf_mul(gen[j + 1], factor);
        }
    }
}

static inline void set_func(uint8_t *mat, uint8_t *is_fn, int x, int y, uint8_t dark)
{
    if (x < 0 || y < 0 || x >= VOCAT_QR_SIZE || y >= VOCAT_QR_SIZE) return;
    mat[y * VOCAT_QR_SIZE + x] = dark ? 1U : 0U;
    is_fn[y * VOCAT_QR_SIZE + x] = 1U;
}

static void draw_finder(uint8_t *mat, uint8_t *is_fn, int ox, int oy)
{
    for (int dy = -1; dy <= 7; ++dy) {
        for (int dx = -1; dx <= 7; ++dx) {
            int x = ox + dx, y = oy + dy;
            if (x < 0 || y < 0 || x >= VOCAT_QR_SIZE || y >= VOCAT_QR_SIZE) continue;
            bool dark = (dx >= 0 && dx <= 6 && dy >= 0 && dy <= 6) &&
                        (dx == 0 || dx == 6 || dy == 0 || dy == 6 ||
                         (dx >= 2 && dx <= 4 && dy >= 2 && dy <= 4));
            set_func(mat, is_fn, x, y, dark ? 1U : 0U);
        }
    }
}

static void draw_alignment(uint8_t *mat, uint8_t *is_fn, int cx, int cy)
{
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            int adx = dx < 0 ? -dx : dx;
            int ady = dy < 0 ? -dy : dy;
            int d = adx > ady ? adx : ady;
            set_func(mat, is_fn, cx + dx, cy + dy, (d != 1) ? 1U : 0U);
        }
    }
}

static void write_format_bits(uint8_t *mat, uint8_t *is_fn, uint16_t fmt)
{
    /* Standard QR format info placement (bit 0 = LSB, bit 14 = MSB) */
    for (int i = 0; i <= 5; ++i) set_func(mat, is_fn, 8, i, (fmt >> i) & 1U);
    set_func(mat, is_fn, 8, 7, (fmt >> 6) & 1U);
    set_func(mat, is_fn, 8, 8, (fmt >> 7) & 1U);
    set_func(mat, is_fn, 7, 8, (fmt >> 8) & 1U);
    for (int i = 9; i < 15; ++i) set_func(mat, is_fn, 14 - i, 8, (fmt >> i) & 1U);

    for (int i = 0; i < 8; ++i) set_func(mat, is_fn, VOCAT_QR_SIZE - 1 - i, 8, (fmt >> i) & 1U);
    for (int i = 8; i < 15; ++i) set_func(mat, is_fn, 8, VOCAT_QR_SIZE - 15 + i, (fmt >> i) & 1U);
    set_func(mat, is_fn, 8, VOCAT_QR_SIZE - 8, 1U); /* Dark module at (8, 17) */
}

static bool mask_cond(int m, int x, int y)
{
    switch (m) {
    case 0: return ((x + y) % 2) == 0;
    case 1: return (y % 2) == 0;
    case 2: return (x % 3) == 0;
    case 3: return ((x + y) % 3) == 0;
    case 4: return (((y / 2) + (x / 3)) % 2) == 0;
    case 5: return ((x * y) % 2 + (x * y) % 3) == 0;
    case 6: return (((x * y) % 2 + (x * y) % 3) % 2) == 0;
    default: return (((x + y) % 2 + (x * y) % 3) % 2) == 0;
    }
}

static int eval_penalty(const uint8_t *mat)
{
    int pen = 0;
    /* Rule 1: runs of 5+ same color in rows and cols */
    for (int y = 0; y < VOCAT_QR_SIZE; ++y) {
        int run = 1;
        for (int x = 1; x < VOCAT_QR_SIZE; ++x) {
            if (mat[y * VOCAT_QR_SIZE + x] == mat[y * VOCAT_QR_SIZE + x - 1]) {
                run++;
                if (run == 5) pen += 3;
                else if (run > 5) pen += 1;
            } else {
                run = 1;
            }
        }
    }
    for (int x = 0; x < VOCAT_QR_SIZE; ++x) {
        int run = 1;
        for (int y = 1; y < VOCAT_QR_SIZE; ++y) {
            if (mat[y * VOCAT_QR_SIZE + x] == mat[(y - 1) * VOCAT_QR_SIZE + x]) {
                run++;
                if (run == 5) pen += 3;
                else if (run > 5) pen += 1;
            } else {
                run = 1;
            }
        }
    }
    /* Rule 2: 2x2 blocks */
    for (int y = 0; y < VOCAT_QR_SIZE - 1; ++y) {
        for (int x = 0; x < VOCAT_QR_SIZE - 1; ++x) {
            uint8_t c = mat[y * VOCAT_QR_SIZE + x];
            if (c == mat[y * VOCAT_QR_SIZE + x + 1] &&
                c == mat[(y + 1) * VOCAT_QR_SIZE + x] &&
                c == mat[(y + 1) * VOCAT_QR_SIZE + x + 1]) {
                pen += 3;
            }
        }
    }
    return pen;
}

bool vocat_qr_encode_v2(const char *text, uint8_t out_modules[VOCAT_QR_SIZE * VOCAT_QR_SIZE])
{
    if (!text || !out_modules) return false;
    size_t len = strlen(text);
    if (len == 0 || len > 32) return false;

    /* 1. Build 34 data codewords (Byte mode: 0100 + 8-bit len + payload + terminator + pad) */
    uint8_t cw[44] = {0};
    int bit_pos = 0;
    #define PUT_BITS(val, nbits) do { \
        for (int _b = (nbits) - 1; _b >= 0; --_b) { \
            if (((val) >> _b) & 1U) cw[bit_pos >> 3] |= (uint8_t)(1U << (7 - (bit_pos & 7))); \
            bit_pos++; \
        } \
    } while (0)

    PUT_BITS(0x4U, 4);
    PUT_BITS((unsigned)len, 8);
    for (size_t i = 0; i < len; ++i) {
        PUT_BITS((uint8_t)text[i], 8);
    }
    int term = 34 * 8 - bit_pos;
    if (term > 4) term = 4;
    if (term > 0) PUT_BITS(0U, term);
    while (bit_pos & 7) PUT_BITS(0U, 1);

    const uint8_t pads[2] = { 0xEC, 0x11 };
    int pi = 0;
    while (bit_pos < 34 * 8) {
        PUT_BITS(pads[pi & 1], 8);
        pi++;
    }
    #undef PUT_BITS

    /* 2. Append 10 Reed-Solomon EC codewords */
    rs_compute_ec(cw, 34, cw + 34, 10);

    /* 3. Place fixed function patterns */
    uint8_t base[VOCAT_QR_SIZE * VOCAT_QR_SIZE] = {0};
    uint8_t is_fn[VOCAT_QR_SIZE * VOCAT_QR_SIZE] = {0};
    draw_finder(base, is_fn, 0, 0);
    draw_finder(base, is_fn, VOCAT_QR_SIZE - 7, 0);
    draw_finder(base, is_fn, 0, VOCAT_QR_SIZE - 7);
    draw_alignment(base, is_fn, 18, 18);
    for (int i = 8; i < VOCAT_QR_SIZE - 8; ++i) {
        set_func(base, is_fn, i, 6, (i & 1) == 0);
        set_func(base, is_fn, 6, i, (i & 1) == 0);
    }
    write_format_bits(base, is_fn, 0); /* Reserve format bits */

    /* 4. Place 44 codewords (352 bits) in zigzag pattern */
    int bi = 0;
    int total_bits = 44 * 8;
    for (int right = VOCAT_QR_SIZE - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        bool upward = (((right + 1) & 2) == 0);
        for (int vert = 0; vert < VOCAT_QR_SIZE; ++vert) {
            int y = upward ? (VOCAT_QR_SIZE - 1 - vert) : vert;
            for (int j = 0; j < 2; ++j) {
                int x = right - j;
                if (!is_fn[y * VOCAT_QR_SIZE + x]) {
                    uint8_t bit = 0;
                    if (bi < total_bits) {
                        bit = (uint8_t)((cw[bi >> 3] >> (7 - (bi & 7))) & 1U);
                        bi++;
                    }
                    base[y * VOCAT_QR_SIZE + x] = bit;
                }
            }
        }
    }

    /* 5. Evaluate masks 0..7 and select lowest-penalty mask (EC-L format strings) */
    static const uint16_t FMT_L[8] = {
        0x77C4, 0x72F3, 0x7DAA, 0x789D, 0x662F, 0x6318, 0x6C41, 0x6976
    };
    int best_pen = 1000000;
    uint8_t cand[VOCAT_QR_SIZE * VOCAT_QR_SIZE];
    uint8_t dummy_fn[VOCAT_QR_SIZE * VOCAT_QR_SIZE];

    for (int m = 0; m < 8; ++m) {
        memcpy(cand, base, sizeof(cand));
        for (int y = 0; y < VOCAT_QR_SIZE; ++y) {
            for (int x = 0; x < VOCAT_QR_SIZE; ++x) {
                if (!is_fn[y * VOCAT_QR_SIZE + x] && mask_cond(m, x, y)) {
                    cand[y * VOCAT_QR_SIZE + x] ^= 1U;
                }
            }
        }
        write_format_bits(cand, dummy_fn, FMT_L[m]);
        int p = eval_penalty(cand);
        if (p < best_pen) {
            best_pen = p;
            memcpy(out_modules, cand, sizeof(cand));
        }
    }
    return true;
}
