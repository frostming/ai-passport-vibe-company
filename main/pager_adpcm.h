// main/pager_adpcm.h —— IMA ADPCM 编码（线协议 v2 帧类型 0x03，纯逻辑，可主机测试）。
//
// 帧 payload：[predictor i16 LE][step index u8][reserved u8 = 0][N 字节 4-bit 码]
//   N 字节承载 2N 个样本，每字节低半字节在前。每帧自包含：头部是“编码第一个码之前”
//   的预测器状态，解码端从头部重新开始，不依赖上一帧。
// 编码器与解码器同步推进（编码每个样本后按解码公式更新状态），因此编码端的状态与
// 桥接解码出的样本逐一一致（见 tools/alma_bridge/lib/adpcm.mjs，本实现与其逐字节相同）。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PAGER_ADPCM_HDR_LEN     4

typedef struct {
    int16_t predictor;
    uint8_t index;        // 0..88
    bool primed;          // false：下一帧以第一个样本作为初始预测器（与桥接参考实现一致）
} pager_adpcm_t;

void pager_adpcm_init(pager_adpcm_t *st);

// 编码一个样本，返回 4-bit 码，并按解码规则更新 st。
uint8_t pager_adpcm_encode_sample(pager_adpcm_t *st, int16_t sample);

// 解码一个 4-bit 码（测试与对照用），按同一规则更新 st，返回重建样本。
int16_t pager_adpcm_decode_nibble(pager_adpcm_t *st, uint8_t code);

// 把 n 个样本（n 必须为偶数）编码为一帧 payload，写入 out。返回写入字节数
// （PAGER_ADPCM_HDR_LEN + n/2）；n 为奇数或 out_size 不足时返回 0，状态不变。
size_t pager_adpcm_encode_frame(pager_adpcm_t *st, const int16_t *pcm, size_t n, uint8_t *out,
                                size_t out_size);

// 解码一帧 payload 到 pcm（至多 max 个样本）。帧短于 4 字节或 step index > 88 返回 0。
size_t pager_adpcm_decode_frame(const uint8_t *frame, size_t len, int16_t *pcm, size_t max);

#ifdef __cplusplus
}
#endif
