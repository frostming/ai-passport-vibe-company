// main/main.c —— Alma 传呼机（Alma Pager）入口：启动流程、应用任务与副作用执行。
//
// 任务与同步一览（详见 README）：
//   按键回调（esp_timer 任务）────┐
//   NimBLE host 任务（链路状态）───┼─► s_events 队列 ─► pager_app 任务（唯一写业务状态）
//   pager_link 任务（BLE 收发）────┤                      ├─ pager_app_handle()（纯逻辑）
//   pager_audio 任务（录音结果）───┘                      ├─ 执行动作：发送/录音/提示音/背光/NVS
//                                                          └─ 持 bsp_lvgl_lock() 重绘界面
//   LVGL 任务（BSP 创建）只负责刷屏；其他任务碰 lv_* 必须持锁。
// 电源：BLE 控制器 modem sleep（广播/连接事件间隙射频休眠），空闲时慢速广播与长连接间隔；
//   30 s 无操作调暗、2 min 熄屏，按键/新提醒唤醒。
// 不进入 deep sleep：deep sleep 会断开 BLE 连接且醒来需重新连接/加密，期间 Mac 推来的审批
//   与提问无法送达；按键唤醒后还要等数秒重连，违背“传呼机随时可响”的定位。
#include <stdio.h>
#include <string.h>

#include "bsp_audio.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_i2c.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "pager_app.h"
#include "pager_audio.h"
#include "pager_ble.h"
#include "pager_bus.h"
#include "pager_fonts.h"
#include "pager_settings.h"
#include "pager_ui.h"

#define PAGER_FW_VERSION     "2.0.0"
#define EVENT_QUEUE_DEPTH    24       // 事件约 40 字节 → 约 1 KB
#define APP_TASK_STACK       8192     // reducer + LVGL 对象创建；动作缓冲在静态区
#define APP_TASK_PRIO        5
#define TICK_MS              100      // reducer 节拍
#define RENDER_MIN_MS        90       // 非按键触发的重绘最小间隔（录音音量条约 10 Hz）
#define BATTERY_PERIOD_MS    30000
#define HEAP_LOG_PERIOD_MS   60000

static const char *TAG = "alma_pager";

static QueueHandle_t s_events;
// 业务状态与动作缓冲只由应用任务访问；体积较大（约 8 KB），放静态区。
static pager_app_t s_app;
static pager_actions_t s_actions;
static bool s_audio_ok;

uint32_t pager_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

bool pager_post(const pager_event_t *ev, uint32_t timeout_ms)
{
    if (s_events == NULL || ev == NULL) return false;
    return xQueueSend(s_events, ev, pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
}

// 按键回调：运行在 button 组件的 esp_timer 任务中，只做映射与非阻塞入队。
static void on_key(bsp_btn_t btn, bsp_btn_ev_t ev, void *user)
{
    (void)user;
    pager_event_t e = { .type = PAGER_EV_KEY, .now_ms = pager_now_ms() };
    e.u.key.key = btn == BSP_BTN_UP ? PAGER_KEY_UP : btn == BSP_BTN_DOWN ? PAGER_KEY_DOWN : PAGER_KEY_OK;
    switch (ev) {
    case BSP_BTN_PRESS: e.u.key.ev = PAGER_KEV_PRESS; break;
    case BSP_BTN_CLICK: e.u.key.ev = PAGER_KEV_CLICK; break;
    case BSP_BTN_DOUBLE: e.u.key.ev = PAGER_KEV_DOUBLE; break;
    case BSP_BTN_LONG: e.u.key.ev = PAGER_KEV_LONG; break;
    case BSP_BTN_RELEASE: e.u.key.ev = PAGER_KEV_RELEASE; break;
    default: return;
    }
    (void)pager_post(&e, 0);
}

static void log_heap(const char *where)
{
    ESP_LOGI(TAG, "[heap] %s: free=%lu min=%lu largest=%lu", where,
             (unsigned long)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned long)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

// 执行 reducer 输出的副作用。运行在应用任务中；BLE 发送只入队，不会阻塞。
static void run_actions(const pager_actions_t *acts)
{
    for (unsigned i = 0; i < acts->count; ++i) {
        const pager_action_t *a = &acts->list[i];
        switch (a->type) {
        case PAGER_ACT_SEND_JSON: {
            esp_err_t err = pager_ble_send_json(a->text, strlen(a->text));
            if (err != ESP_OK) ESP_LOGW(TAG, "发送失败: %s", esp_err_to_name(err));
            break;
        }
        case PAGER_ACT_REC_START:
            if (s_audio_ok) {
                pager_audio_rec_start((uint32_t)a->arg);
            } else {
                // 音频不可用：立即上报失败，让界面显示错误而不是卡在录音页。
                pager_event_t ev = { .type = PAGER_EV_REC_DONE, .now_ms = pager_now_ms() };
                ev.u.rec.seq = (uint32_t)a->arg;
                ev.u.rec.result = PAGER_REC_FAILED;
                (void)pager_post(&ev, 0);
            }
            break;
        case PAGER_ACT_REC_STOP:
            pager_audio_rec_stop((uint32_t)a->arg, false);
            break;
        case PAGER_ACT_REC_CANCEL:
            pager_audio_rec_stop((uint32_t)a->arg, true);
            break;
        case PAGER_ACT_CHIME:
            if (s_audio_ok) pager_audio_chime((pager_chime_t)a->arg, pager_volume_percent(s_app.volume));
            break;
        case PAGER_ACT_BACKLIGHT:
            bsp_display_backlight((uint8_t)a->arg);
            break;
        case PAGER_ACT_FORGET_PAIRING:
            pager_ble_forget();
            ESP_LOGI(TAG, "已请求删除全部 BLE 绑定");
            break;
        case PAGER_ACT_SAVE_VOLUME:
            pager_settings_save_volume((uint8_t)a->arg);
            break;
        case PAGER_ACT_LINK_FAST:
            pager_ble_set_fast(a->arg != 0);
            break;
        }
    }
}

static void handle(const pager_event_t *ev, bool *dirty)
{
    pager_app_handle(&s_app, ev, &s_actions);
    run_actions(&s_actions);
    if (s_actions.render) *dirty = true;
}

static void app_task(void *arg)
{
    (void)arg;
    uint32_t last_tick = pager_now_ms();
    uint32_t last_render = 0;
    uint32_t last_battery = 0;
    uint32_t last_heap = pager_now_ms();
    bool dirty = true;
    bool first_battery = true;

    for (;;) {
        pager_event_t ev;
        bool urgent = false;
        if (xQueueReceive(s_events, &ev, pdMS_TO_TICKS(TICK_MS)) == pdTRUE) {
            handle(&ev, &dirty);
            urgent = ev.type == PAGER_EV_KEY || ev.type == PAGER_EV_MSG || ev.type == PAGER_EV_LINK;
        }
        uint32_t now = pager_now_ms();
        if (now - last_tick >= TICK_MS) {
            pager_event_t t = { .type = PAGER_EV_TICK, .now_ms = now };
            handle(&t, &dirty);
            last_tick = now;
        }
        if (first_battery || now - last_battery >= BATTERY_PERIOD_MS) {
            // CW2017 读数是一次 I2C 事务（约 1 ms），放在应用任务里可接受。
            pager_event_t b = { .type = PAGER_EV_BATTERY, .now_ms = now };
            b.u.battery = bsp_battery_soc();
            handle(&b, &dirty);
            last_battery = now;
            first_battery = false;
        }
        if (now - last_heap >= HEAP_LOG_PERIOD_MS) {
            log_heap("运行中");
            last_heap = now;
        }
        if (dirty && (urgent || now - last_render >= RENDER_MIN_MS)) {
            if (bsp_lvgl_lock(200)) {
                pager_ui_render(&s_app);
                bsp_lvgl_unlock();
                dirty = false;
                last_render = now;
            }
        }
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "Alma 传呼机 %s 启动", PAGER_FW_VERSION);
    log_heap("启动");

    // 1. 显示（硬依赖）：先黑屏渲染启动画面再点亮背光，避免看到未初始化的显存。
    bsp_i2c_init();
    if (bsp_display_init() != ESP_OK || !bsp_lvgl_init()) {
        ESP_LOGE(TAG, "显示/LVGL 初始化失败，无法继续");
        return;
    }
    bsp_display_backlight(0);
    pager_fonts_init();
    if (bsp_lvgl_lock(1000)) {
        pager_ui_init();
        // 启动自检：确认字体链能覆盖中文/全角标点/替代符，并确认缺字会显示占位。
        ESP_LOGI(TAG, "字形自检: 中=%d ，=%d U+FFFD=%d 龘(应缺)=%d",
                 pager_font_has_glyph(pager_font_body(), 0x4E2D),
                 pager_font_has_glyph(pager_font_body(), 0xFF0C),
                 pager_font_has_glyph(pager_font_body(), 0xFFFD),
                 pager_font_has_glyph(pager_font_body(), 0x9F98));
        bsp_lvgl_unlock();
    }
    bsp_display_backlight(PAGER_BL_FULL);

    // 2. 设置与身份（NVS 必须先于 BLE：绑定存储在 NVS）
    s_events = xQueueCreate(EVENT_QUEUE_DEPTH, sizeof(pager_event_t));
    if (s_events == NULL) {
        ESP_LOGE(TAG, "事件队列创建失败");
        return;
    }
    const bool nvs_ok = pager_settings_init() == ESP_OK;
    const uint8_t volume = nvs_ok ? pager_settings_load_volume(2) : 2;
    pager_ble_ident_t id = { 0 };
    if (pager_ble_ident(&id) != ESP_OK) {
        snprintf(id.name, sizeof(id.name), "AlmaPager");
        snprintf(id.dev, sizeof(id.dev), "AP-000000");
    }
    ESP_LOGI(TAG, "设备 %s（%s，%s）", id.dev, id.name, id.addr);
    // 语音 seq 起点随机（桥接按 dev+seq 缓存最近 64 段转写，重启后不能从 1 重来）。
    uint32_t seq_seed = (esp_random() & 0x3fffffffu) + 1u;
    pager_app_init(&s_app, id.dev, PAGER_FW_VERSION, id.name, id.addr, volume, seq_seed,
                   pager_now_ms());

    // 3. 外设（软依赖：失败只降级相关功能）
    s_audio_ok = bsp_audio_init() == ESP_OK && pager_audio_start() == ESP_OK;
    if (!s_audio_ok) ESP_LOGW(TAG, "音频不可用：提示音与语音功能关闭");
    if (bsp_battery_init() != ESP_OK) ESP_LOGW(TAG, "电量计不可用，右上角显示 --");

    // 4. 应用任务先于输入与 BLE 启动，保证它们的事件有人消费。
    if (xTaskCreate(app_task, "pager_app", APP_TASK_STACK, NULL, APP_TASK_PRIO, NULL) != pdPASS) {
        ESP_LOGE(TAG, "应用任务创建失败");
        return;
    }
    if (bsp_button_init(on_key, NULL) != ESP_OK) ESP_LOGE(TAG, "按键初始化失败");

    // 5. BLE：无需配网，开机即广播。失败时状态条停在“蓝牙启动中”。
    if (!nvs_ok) ESP_LOGW(TAG, "NVS 不可用：BLE 绑定无法持久化");
    esp_err_t err = pager_ble_start(&id, PAGER_FW_VERSION);
    if (err != ESP_OK) ESP_LOGE(TAG, "BLE 启动失败: %s", esp_err_to_name(err));
    log_heap("BLE 启动后");
}
