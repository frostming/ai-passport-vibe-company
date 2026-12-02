// main/pager_adpcm.c —— IMA ADPCM 编码/解码。详见 pager_adpcm.h。
#include "pager_adpcm.h"

static const int16_t STEP_TABLE[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,
    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,
    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,   230,   253,   279,
    307,   337,   371,   408,   449,   494,   544,   598,   658,   724,   796,   876,   963,
    1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,  2272,  2499,  2749,  3024,  3327,
    3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,  9493,  10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

static const int8_t INDEX_TABLE[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };

void pager_adpcm_init(pager_adpcm_t *st)
{
    st->predictor = 0;
    st->index = 0;
    st->primed = false;
}

int16_t pager_adpcm_decode_nibble(pager_adpcm_t *st, uint8_t code)
{
    code &= 0x0f;
    int32_t step = STEP_TABLE[st->index];
    int32_t diff = step >> 3;
    if (code & 4) diff += step;
    if (code & 2) diff += step >> 1;
    if (code & 1) diff += step >> 2;
    int32_t p = (code & 8) ? (int32_t)st->predictor - diff : (int32_t)st->predictor + diff;
    if (p > 32767) p = 32767;
    if (p < -32768) p = -32768;
    st->predictor = (int16_t)p;
    int idx = (int)st->index + INDEX_TABLE[code];
    if (idx < 0) idx = 0;
    if (idx > 88) idx = 88;
    st->index = (uint8_t)idx;
    return st->predictor;
}

uint8_t pager_adpcm_encode_sample(pager_adpcm_t *st, int16_t sample)
{
    int32_t step = STEP_TABLE[st->index];
    int32_t diff = (int32_t)sample - st->predictor;
    uint8_t code = 0;
    if (diff < 0) {
        code = 8;
        diff = -diff;
    }
    if (diff >= step) {
        code |= 4;
        diff -= step;
    }
    if (diff >= (step >> 1)) {
        code |= 2;
        diff -= step >> 1;
    }
    if (diff >= (step >> 2)) code |= 1;
    (void)pager_adpcm_decode_nibble(st, code);   // 与解码端保持同步
    return code;
}

size_t pager_adpcm_encode_frame(pager_adpcm_t *st, const int16_t *pcm, size_t n, uint8_t *out,
                                size_t out_size)
{
    if ((n & 1u) != 0 || out_size < PAGER_ADPCM_HDR_LEN + n / 2) return 0;
    if (!st->primed) {
        st->predictor = n ? pcm[0] : 0;
        st->index = 0;
        st->primed = true;
    }
    uint16_t p = (uint16_t)st->predictor;
    out[0] = (uint8_t)(p & 0xff);
    out[1] = (uint8_t)(p >> 8);
    out[2] = st->index;
    out[3] = 0;
    for (size_t i = 0; i < n; i += 2) {
        uint8_t lo = pager_adpcm_encode_sample(st, pcm[i]);
        uint8_t hi = pager_adpcm_encode_sample(st, pcm[i + 1]);
        out[PAGER_ADPCM_HDR_LEN + i / 2] = (uint8_t)(lo | (hi << 4));
    }
    return PAGER_ADPCM_HDR_LEN + n / 2;
}

size_t pager_adpcm_decode_frame(const uint8_t *frame, size_t len, int16_t *pcm, size_t max)
{
    if (len < PAGER_ADPCM_HDR_LEN || frame[2] > 88) return 0;
    pager_adpcm_t st = {
        .predictor = (int16_t)(uint16_t)(frame[0] | ((uint16_t)frame[1] << 8)),
        .index = frame[2],
        .primed = true,
    };
    size_t n = 0;
    for (size_t i = PAGER_ADPCM_HDR_LEN; i < len && n + 2 <= max; ++i) {
        pcm[n++] = pager_adpcm_decode_nibble(&st, frame[i] & 0x0f);
        pcm[n++] = pager_adpcm_decode_nibble(&st, frame[i] >> 4);
    }
    return n;
}
