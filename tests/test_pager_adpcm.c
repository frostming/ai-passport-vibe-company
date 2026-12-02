// tests/test_pager_adpcm.c —— IMA ADPCM 编码器（线协议 v2 帧类型 0x03）。
//
// 参考向量与桥接测试共享：
// - 手算的半字节展开与边界钳位，与 tools/alma_bridge/tests/adpcm.test.mjs 中
//   “reference vectors” 用例逐值相同；
// - 跨实现向量：桥接 lib/adpcm.mjs 的 AdpcmEncoder 对同一 32 样本信号（440 Hz +
//   1700 Hz 正弦，16 kHz）分两帧编码的输出字节，固件编码器必须逐字节相同。
#include <math.h>
#include <stdint.h>

#include "pager_adpcm.h"
#include "pager_test.h"

#ifndef M_PI   // -std=c11 下 glibc 不定义 M_PI
#define M_PI 3.14159265358979323846
#endif

static size_t frame(int16_t predictor, uint8_t index, const uint8_t *codes, size_t n,
                    uint8_t *out)
{
    out[0] = (uint8_t)((uint16_t)predictor & 0xff);
    out[1] = (uint8_t)((uint16_t)predictor >> 8);
    out[2] = index;
    out[3] = 0;
    if (n > 0) memcpy(out + 4, codes, n);
    return 4 + n;
}

static void test_reference_vectors(void)
{
    uint8_t f[16];
    int16_t pcm[16];
    size_t n = frame(0, 0, (const uint8_t[]){ 0xf7, 0x80 }, 2, f);
    CHECK_INT(pager_adpcm_decode_frame(f, n, pcm, 16), 4);
    CHECK_INT(pcm[0], 11);
    CHECK_INT(pcm[1], -19);
    CHECK_INT(pcm[2], -15);
    CHECK_INT(pcm[3], -18);
    n = frame(32760, 88, (const uint8_t[]){ 0x07 }, 1, f);
    CHECK_INT(pager_adpcm_decode_frame(f, n, pcm, 16), 2);
    CHECK_INT(pcm[0], 32767);
    CHECK_INT(pcm[1], 32767);
    n = frame(-32760, 88, (const uint8_t[]){ 0x0f }, 1, f);
    CHECK_INT(pager_adpcm_decode_frame(f, n, pcm, 16), 2);
    CHECK_INT(pcm[0], -32768);
    CHECK_INT(pcm[1], -28673);
    n = frame(100, 0, (const uint8_t[]){ 0x00, 0x00 }, 2, f);
    CHECK_INT(pager_adpcm_decode_frame(f, n, pcm, 16), 4);
    CHECK_INT(pcm[3], 100);
    // 空帧合法；短帧与非法 step index 被忽略。
    n = frame(5, 3, NULL, 0, f);
    CHECK_INT(pager_adpcm_decode_frame(f, n, pcm, 16), 0);
    CHECK_INT(pager_adpcm_decode_frame(f, 3, pcm, 16), 0);
    n = frame(0, 89, (const uint8_t[]){ 0x11 }, 1, f);
    CHECK_INT(pager_adpcm_decode_frame(f, n, pcm, 16), 0);
}

static void test_bridge_cross_vector(void)
{
    static const int16_t sig[32] = {
        0,     3233,  5627,  6688,  6461,  5498,  4605,  4486,  5431,   7185,  9050,
        10186, 9974,  8280,  5526,  2513,  92,    -1192, -1316, -775,   -351,  -764,
        -2345, -4879, -7682, -9885, -10798, -10194, -8406, -6180, -4356, -3510,
    };
    static const uint8_t want_a[12] = { 0x00, 0x00, 0x00, 0x00, 0x70, 0x77,
                                        0x77, 0x77, 0x27, 0x12, 0xb8, 0xbd };
    static const uint8_t want_b[12] = { 0x53, 0x0a, 0x3e, 0x00, 0xab, 0x00,
                                        0x80, 0xdc, 0xbb, 0x09, 0x53, 0x13 };
    pager_adpcm_t st;
    pager_adpcm_init(&st);
    uint8_t out[32];
    CHECK_INT(pager_adpcm_encode_frame(&st, sig, 16, out, sizeof(out)), 12);
    CHECK(memcmp(out, want_a, sizeof(want_a)) == 0);
    CHECK_INT(pager_adpcm_encode_frame(&st, sig + 16, 16, out, sizeof(out)), 12);
    CHECK(memcmp(out, want_b, sizeof(want_b)) == 0);
    CHECK_INT(out[3], 0);   // reserved
    // 奇数样本数与缓冲不足：拒绝且状态不变。
    pager_adpcm_t before = st;
    CHECK_INT(pager_adpcm_encode_frame(&st, sig, 3, out, sizeof(out)), 0);
    CHECK_INT(pager_adpcm_encode_frame(&st, sig, 16, out, 11), 0);
    CHECK_INT(st.predictor, before.predictor);
    CHECK_INT(st.index, before.index);
}

static double snr_db(const int16_t *a, const int16_t *b, size_t n)
{
    double sig = 0, noise = 0;
    for (size_t i = 0; i < n; ++i) {
        double d = (double)a[i] - b[i];
        sig += (double)a[i] * a[i];
        noise += d * d;
    }
    return noise == 0 ? 200.0 : 10.0 * log10(sig / noise);
}

static void test_round_trip_snr_and_self_contained(void)
{
    enum { N = 16384, FRAME = 256 };   // 约 1 s，帧长与固件一致（256 样本 = 16 ms）
    static int16_t pcm[N], dec[N];
    uint32_t lcg = 7;
    for (size_t i = 0; i < N; ++i) {
        lcg = lcg * 1103515245u + 12345u;
        double noise = ((double)((lcg >> 16) & 0x7fff) / 32768.0 - 0.5) * 600.0;
        double v = 9000.0 * sin(2 * M_PI * 300.0 * i / 16000.0) +
                   4000.0 * sin(2 * M_PI * 1250.0 * i / 16000.0) + noise;
        pcm[i] = (int16_t)lrint(v);
    }
    pager_adpcm_t st;
    pager_adpcm_init(&st);
    uint8_t f[4 + FRAME / 2];
    uint8_t saved[4 + FRAME / 2];
    for (size_t i = 0; i < N; i += FRAME) {
        size_t n = pager_adpcm_encode_frame(&st, pcm + i, FRAME, f, sizeof(f));
        CHECK_INT(n, 4 + FRAME / 2);
        CHECK(f[2] <= 88);
        CHECK_INT(f[3], 0);
        // 每帧单独解码（不带上一帧状态）。
        CHECK_INT(pager_adpcm_decode_frame(f, n, dec + i, FRAME), FRAME);
        if (i == FRAME * 10) memcpy(saved, f, sizeof(saved));
    }
    double snr = snr_db(pcm, dec, N);
    if (!(snr > 20.0)) fprintf(stderr, "SNR %.1f dB\n", snr);
    CHECK(snr > 20.0);
    // 自包含：中间某帧单独解码结果等于顺序解码时的结果。
    int16_t alone[FRAME];
    CHECK_INT(pager_adpcm_decode_frame(saved, sizeof(saved), alone, FRAME), FRAME);
    CHECK(memcmp(alone, dec + FRAME * 10, sizeof(alone)) == 0);
    // 满幅方波也不能溢出（钳位）。
    pager_adpcm_init(&st);
    int16_t sq[64];
    for (int i = 0; i < 64; ++i) sq[i] = (i / 8) % 2 ? 32767 : -32768;
    size_t n = pager_adpcm_encode_frame(&st, sq, 64, f, sizeof(f));
    CHECK_INT(n, 36);
    CHECK_INT(pager_adpcm_decode_frame(f, n, dec, 64), 64);
}

int main(void)
{
    test_reference_vectors();
    test_bridge_cross_vector();
    test_round_trip_snr_and_self_contained();
    PAGER_TEST_DONE("test_pager_adpcm");
}
