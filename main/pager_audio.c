// main/pager_audio.c —— 提示音与录音推流实现。详见 pager_audio.h。
#include "pager_audio.h"

#include <math.h>
#include <string.h>

#include "bsp_audio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "pager_adpcm.h"
#include "pager_ble.h"
#include "pager_bus.h"
#include "pager_proto.h"

static const char *TAG = "pager_audio";

#define AUDIO_RATE          16000
#define AUDIO_READ_SAMPLES  1024                    // 每次 I2S 读取 1024 样本 = 64 ms
#define AUDIO_READ_MS       64
// 每个 0x03 帧 256 样本（16 ms）：payload 4 + 128 = 132 字节，加帧头 135 字节，
// 一次 notify（MTU 247 时 244 字节）就能装下，帧间不必等待重组。
#define ADPCM_FRAME_SAMPLES 256
#define ADPCM_PAYLOAD       (PAGER_ADPCM_HDR_LEN + ADPCM_FRAME_SAMPLES / 2)
#define AUDIO_SEND_WAIT_MS  1000                    // 发送环持续满（链路拥塞）超过此时长判失败
#define AUDIO_IDLE_SLEEP_MS 10000                   // 空闲多久后让 codec 休眠
#define AUDIO_CHUNK         256                     // 提示音生成分块（样本）

typedef enum { CMD_CHIME = 0, CMD_REC_START, CMD_REC_STOP, CMD_REC_CANCEL } cmd_type_t;

typedef struct {
    cmd_type_t type;
    uint32_t arg;      // seq 或 pager_chime_t
    uint8_t volume;    // 提示音音量百分比
} audio_cmd_t;

static QueueHandle_t s_q;
static bool s_ready;
static bool s_asleep;   // codec 是否处于 bsp_audio_sleep 状态（只由音频任务读写）

// 录音缓冲：一次 I2S 读取的 PCM 与一帧 ADPCM payload。静态分配，只由音频任务使用。
static int16_t s_pcm[AUDIO_READ_SAMPLES];
static uint8_t s_adpcm[ADPCM_PAYLOAD];
static int16_t s_chunk[AUDIO_CHUNK];

// ---------------------------------------------------------------------------
// 提示音：正弦 + 5 ms 起落包络，避免爆音。
// ---------------------------------------------------------------------------
typedef struct { uint16_t hz; uint16_t ms; } note_t;   // hz=0 为静音

static void play_notes(const note_t *notes, size_t count)
{
    const float amp = 9000.0f;   // 约 -11 dBFS，留出音量 API 的余量
    for (size_t n = 0; n < count; ++n) {
        uint32_t total = (uint32_t)notes[n].ms * AUDIO_RATE / 1000;
        uint32_t ramp = AUDIO_RATE / 200;   // 5 ms
        float phase = 0.0f;
        float step = 2.0f * (float)M_PI * (float)notes[n].hz / (float)AUDIO_RATE;
        for (uint32_t i = 0; i < total;) {
            size_t k = 0;
            for (; k < AUDIO_CHUNK && i < total; ++k, ++i) {
                float env = 1.0f;
                if (i < ramp) env = (float)i / (float)ramp;
                else if (total - i < ramp) env = (float)(total - i) / (float)ramp;
                s_chunk[k] = notes[n].hz ? (int16_t)(amp * env * sinf(phase)) : 0;
                phase += step;
                if (phase > 2.0f * (float)M_PI) phase -= 2.0f * (float)M_PI;
            }
            if (bsp_audio_write(s_chunk, k * sizeof(int16_t)) != ESP_OK) return;
        }
    }
    // 结尾补 40 ms 静音，把 DMA 中的最后一段推出去，避免下次播放带出残音。
    memset(s_chunk, 0, sizeof(s_chunk));
    for (int i = 0; i < 3; ++i) bsp_audio_write(s_chunk, sizeof(s_chunk));
}

static void play_chime(pager_chime_t kind, uint8_t volume)
{
    // 审批/提问：两声上行（A5 → E6），最醒目；完成：一声 C6；错误：两声下行；已发送：短促 G6。
    static const note_t NOTES_ALERT[] = { { 880, 90 }, { 0, 40 }, { 1320, 140 } };
    static const note_t NOTES_DONE[] = { { 1047, 130 } };
    static const note_t NOTES_ERROR[] = { { 660, 120 }, { 0, 30 }, { 440, 160 } };
    static const note_t NOTES_SENT[] = { { 1568, 60 } };
    bsp_audio_set_volume(volume);
    switch (kind) {
    case PAGER_CHIME_ALERT: play_notes(NOTES_ALERT, 3); break;
    case PAGER_CHIME_DONE: play_notes(NOTES_DONE, 1); break;
    case PAGER_CHIME_ERROR: play_notes(NOTES_ERROR, 3); break;
    default: play_notes(NOTES_SENT, 1); break;
    }
}

// ---------------------------------------------------------------------------
// 录音
// ---------------------------------------------------------------------------
static void post_done(uint32_t seq, pager_rec_result_t r, uint32_t dur)
{
    pager_event_t ev = { .type = PAGER_EV_REC_DONE, .now_ms = pager_now_ms() };
    ev.u.rec.seq = seq;
    ev.u.rec.result = r;
    ev.u.rec.duration_ms = dur;
    if (!pager_post(&ev, 1000)) ESP_LOGE(TAG, "REC_DONE 投递失败 seq=%lu", (unsigned long)seq);
}

static void record(uint32_t seq)
{
    pager_rec_result_t result = PAGER_REC_ENDED;
    uint32_t frames = 0;
    int16_t *pcm = s_pcm;
    pager_adpcm_t enc;
    pager_adpcm_init(&enc);   // 每段录音重新开始；每帧头部自带解码状态

    // 丢弃一帧：I2S RX DMA 在空闲期间积压的旧数据（含按键声）不发给桥接。
    if (bsp_audio_read(pcm, sizeof(s_pcm)) != ESP_OK) {
        post_done(seq, PAGER_REC_FAILED, 0);
        return;
    }
    ESP_LOGI(TAG, "开始录音 seq=%lu", (unsigned long)seq);

    for (;;) {
        // 1. 非阻塞检查停止命令（提示音命令在录音期间丢弃）。
        audio_cmd_t c;
        bool stop = false;
        while (xQueueReceive(s_q, &c, 0) == pdTRUE) {
            if ((c.type == CMD_REC_STOP || c.type == CMD_REC_CANCEL) && c.arg == seq) {
                stop = true;
                if (c.type == CMD_REC_CANCEL) result = PAGER_REC_CANCELLED;
            }
        }
        if (stop) break;
        // 2. 读满一块（阻塞约 64 ms；I2S 时钟决定节奏，发送不会超过实时速率）。
        if (bsp_audio_read(pcm, sizeof(s_pcm)) != ESP_OK) {
            result = PAGER_REC_FAILED;
            break;
        }
        // 3. 音量（峰值）供界面显示：每 4 帧（约 0.25 s）上报一次。
        if ((frames & 3) == 0) {
            int peak = 0;
            for (int i = 0; i < AUDIO_READ_SAMPLES; i += 4) {
                int v = pcm[i] < 0 ? -pcm[i] : pcm[i];
                if (v > peak) peak = v;
            }
            pager_event_t ev = { .type = PAGER_EV_REC_LEVEL, .now_ms = pager_now_ms() };
            ev.u.level = peak * 100 / 12000;
            (void)pager_post(&ev, 0);
        }
        // 4. IMA ADPCM 编码（4:1）并推流：4 帧 × 135 字节 ≈ 8.4 KB/s。发送环满时最多等待
        //    AUDIO_SEND_WAIT_MS（BLE 拥塞），仍发不出去则判失败，避免无限积压。
        bool sent = true;
        for (int i = 0; i < AUDIO_READ_SAMPLES && sent; i += ADPCM_FRAME_SAMPLES) {
            size_t n = pager_adpcm_encode_frame(&enc, pcm + i, ADPCM_FRAME_SAMPLES, s_adpcm,
                                                sizeof(s_adpcm));
            sent = n > 0 &&
                   pager_ble_send_audio(PAGER_FRAME_ADPCM, s_adpcm, n, AUDIO_SEND_WAIT_MS) == ESP_OK;
        }
        if (!sent) {
            result = PAGER_REC_FAILED;
            break;
        }
        frames++;
        if (frames * AUDIO_READ_MS >= PAGER_VOICE_MAX_MS) break;   // 30 s 上限（协议约定）
    }
    uint32_t dur = frames * AUDIO_READ_MS;
    ESP_LOGI(TAG, "录音结束 seq=%lu %lu ms result=%d", (unsigned long)seq, (unsigned long)dur, result);
    post_done(seq, result, dur);
}

// ---------------------------------------------------------------------------
// 任务
// ---------------------------------------------------------------------------
static bool ensure_awake(void)
{
    if (!s_asleep) return true;
    esp_err_t err = bsp_audio_wake();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "codec 唤醒失败: %s", esp_err_to_name(err));
        return false;
    }
    s_asleep = false;
    return true;
}

static void audio_task(void *arg)
{
    (void)arg;
    for (;;) {
        audio_cmd_t c;
        if (xQueueReceive(s_q, &c, pdMS_TO_TICKS(AUDIO_IDLE_SLEEP_MS)) != pdTRUE) {
            if (!s_asleep) {
                // 调用前已无 PCM 读写（本任务是唯一读写者）。
                esp_err_t err = bsp_audio_sleep();
                if (err == ESP_OK) {
                    s_asleep = true;
                } else {
                    ESP_LOGW(TAG, "codec 休眠失败: %s", esp_err_to_name(err));
                }
            }
            continue;
        }
        switch (c.type) {
        case CMD_CHIME:
            if (c.volume > 0 && ensure_awake()) play_chime((pager_chime_t)c.arg, c.volume);
            break;
        case CMD_REC_START:
            if (ensure_awake()) {
                record(c.arg);
            } else {
                post_done(c.arg, PAGER_REC_FAILED, 0);
            }
            break;
        default:
            break;   // 不在录音中的 STOP/CANCEL：已过期，忽略
        }
    }
}

esp_err_t pager_audio_start(void)
{
    if (s_ready) return ESP_OK;
    esp_err_t err = bsp_audio_set_format(AUDIO_RATE, 16, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "设置音频格式失败: %s", esp_err_to_name(err));
        return err;
    }
    s_q = xQueueCreate(6, sizeof(audio_cmd_t));
    if (s_q == NULL) return ESP_ERR_NO_MEM;
    // 优先级高于应用/链路任务（5），保证 I2S 读写及时；它大部分时间阻塞在队列或 I2S 上。
    if (xTaskCreate(audio_task, "pager_audio", 4096, NULL, 6, NULL) != pdPASS) {
        vQueueDelete(s_q);
        s_q = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_ready = true;
    return ESP_OK;
}

static void send_cmd(cmd_type_t t, uint32_t arg, uint8_t vol)
{
    if (!s_ready) {
        if (t == CMD_REC_START) post_done(arg, PAGER_REC_FAILED, 0);
        return;
    }
    audio_cmd_t c = { .type = t, .arg = arg, .volume = vol };
    if (xQueueSend(s_q, &c, pdMS_TO_TICKS(50)) != pdTRUE) {
        ESP_LOGW(TAG, "音频命令队列已满，丢弃 type=%d", t);
        if (t == CMD_REC_START) post_done(arg, PAGER_REC_FAILED, 0);
    }
}

void pager_audio_chime(pager_chime_t kind, uint8_t volume_pct)
{
    if (volume_pct == 0) return;
    send_cmd(CMD_CHIME, (uint32_t)kind, volume_pct);
}

void pager_audio_rec_start(uint32_t seq)
{
    send_cmd(CMD_REC_START, seq, 0);
}

void pager_audio_rec_stop(uint32_t seq, bool cancel)
{
    send_cmd(cancel ? CMD_REC_CANCEL : CMD_REC_STOP, seq, 0);
}
