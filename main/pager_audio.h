// main/pager_audio.h —— 提示音与按住说话录音推流（音频工作任务）。
//
// 任务模型：pager_audio 任务（优先级 6，栈 4 KB）独占 bsp_audio_read/write（阻塞调用）。
// 其他任务只通过非阻塞命令队列交互，所以按键回调、LVGL 与应用任务永远不会被 I2S 卡住。
// 格式固定 16 kHz / 16 bit / 单声道（与线协议音频格式一致，不需要重采样或切换格式）。
// 录音每次读 1024 样本（64 ms），编码为 4 个自包含的 IMA ADPCM 帧（0x03，每帧 256 样本、
// payload 132 字节）经 BLE 发送，约 8.4 KB/s；不分配整段录音缓冲，上限 30 s。
// 空闲 10 s 后让 ES8311 进入软件 suspend（bsp_audio_sleep），下次使用前唤醒。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "pager_app.h"

#ifdef __cplusplus
extern "C" {
#endif

// 启动音频任务。要求 bsp_audio_init() 已成功。失败时音频功能整体不可用（调用其余
// 接口安全，录音会立即上报失败）。
esp_err_t pager_audio_start(void);

// 播放提示音（非阻塞，排队）。volume_pct 为 0 时直接忽略。录音期间的提示音被丢弃，
// 避免把提示音录进语音。
void pager_audio_chime(pager_chime_t kind, uint8_t volume_pct);

// 开始录音并推流 seq。结束时通过 PAGER_EV_REC_DONE 上报（含时长与结果）。
void pager_audio_rec_start(uint32_t seq);

// 结束录音。cancel=true 时上报 PAGER_REC_CANCELLED。
void pager_audio_rec_stop(uint32_t seq, bool cancel);

#ifdef __cplusplus
}
#endif
